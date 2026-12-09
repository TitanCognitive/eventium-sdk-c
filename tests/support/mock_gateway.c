/*
 * The in-process HTTP server. See mock_gateway.h for why it is real.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 */

#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#  define _DEFAULT_SOURCE 1
#endif

#include "mock_gateway.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
typedef SOCKET ev_socket;
#  define EV_INVALID_SOCKET INVALID_SOCKET
#  define ev_close_socket closesocket
#  define ev_socket_errno WSAGetLastError()
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <netinet/in.h>
#  include <pthread.h>
#  include <sys/socket.h>
#  include <time.h>
#  include <unistd.h>
typedef int ev_socket;
#  define EV_INVALID_SOCKET (-1)
#  define ev_close_socket close
#  define ev_socket_errno errno
#endif

#define EV_MOCK_MAX_RESPONSES 32
#define EV_MOCK_MAX_REQUESTS 64
#define EV_MOCK_MAX_PIECES 16

typedef struct {
    int status;
    char *content_type;
    char *extra_headers;
    char *pieces[EV_MOCK_MAX_PIECES];
    size_t piece_count;
    bool chunked;
    int delay_ms;
    /* > 0 means: send this many body bytes and close without the rest. */
    size_t truncate_after;
} ev_mock_response;

struct ev_mock {
    ev_socket listener;
    char base_url[64];
    ev_mock_response responses[EV_MOCK_MAX_RESPONSES];
    size_t response_count;
    size_t served;
    ev_mock_request requests[EV_MOCK_MAX_REQUESTS];
    size_t request_count;
    volatile int stopping;
    volatile int accept_failed;
#if defined(_WIN32)
    HANDLE thread;
    CRITICAL_SECTION lock;
#else
    pthread_t thread;
    pthread_mutex_t lock;
#endif
};

/* ------------------------------------------------------------ primitives */

static void ev_mock_lock(ev_mock_t *mock)
{
#if defined(_WIN32)
    EnterCriticalSection(&mock->lock);
#else
    pthread_mutex_lock(&mock->lock);
#endif
}

static void ev_mock_unlock(ev_mock_t *mock)
{
#if defined(_WIN32)
    LeaveCriticalSection(&mock->lock);
#else
    pthread_mutex_unlock(&mock->lock);
#endif
}

static void ev_mock_sleep(int milliseconds)
{
    if (milliseconds <= 0) {
        return;
    }
#if defined(_WIN32)
    Sleep((DWORD)milliseconds);
#else
    struct timespec wait;
    wait.tv_sec = milliseconds / 1000;
    wait.tv_nsec = (long)(milliseconds % 1000) * 1000000L;
    (void)nanosleep(&wait, NULL);
#endif
}

static char *ev_mock_strdup(const char *text)
{
    if (!text) {
        return NULL;
    }
    size_t len = strlen(text);
    char *copy = (char *)malloc(len + 1);
    if (copy) {
        memcpy(copy, text, len + 1);
    }
    return copy;
}

/*
 * MSG_NOSIGNAL, because several tests make the client abandon a transfer
 * mid-flight -- a timeout, a cancellation -- and the next write from this
 * server then hits a closed socket. Without this flag that raises SIGPIPE,
 * whose default action KILLS THE PROCESS: the test binary dies silently, with
 * the output of every test that already passed still sitting in the stdio
 * buffer. It reads exactly like a crash in the SDK.
 */
#if defined(_WIN32)
#  define EV_SEND_FLAGS 0
#elif defined(MSG_NOSIGNAL)
#  define EV_SEND_FLAGS MSG_NOSIGNAL
#else
/* macOS and the older BSDs have no MSG_NOSIGNAL; they use the SO_NOSIGPIPE
 * socket option instead, set in ev_mock_loop when the connection is
 * accepted. */
#  define EV_SEND_FLAGS 0
#endif

static int ev_mock_send_all(ev_socket socket_fd, const char *bytes, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
#if defined(_WIN32)
        int wrote = send(socket_fd, bytes + sent, (int)(len - sent), EV_SEND_FLAGS);
#else
        ssize_t wrote = send(socket_fd, bytes + sent, len - sent, EV_SEND_FLAGS);
#endif
        if (wrote <= 0) {
            /* The client went away. That is a normal outcome for the timeout
             * and cancellation tests, not an error to report. */
            return -1;
        }
        sent += (size_t)wrote;
    }
    return 0;
}

static int ev_mock_send_str(ev_socket socket_fd, const char *text)
{
    return ev_mock_send_all(socket_fd, text, strlen(text));
}

static const char *ev_mock_reason(int status)
{
    switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 307: return "Temporary Redirect";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 422: return "Unprocessable Entity";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default:  return "Status";
    }
}

/* ------------------------------------------------------------- responding */

static void ev_mock_write_response(ev_socket client, const ev_mock_response *response)
{
    char head[1024];
    size_t body_len = 0;
    for (size_t i = 0; i < response->piece_count; i++) {
        body_len += strlen(response->pieces[i]);
    }

    if (response->chunked) {
        (void)snprintf(head, sizeof(head),
                       "HTTP/1.1 %d %s\r\n"
                       "Content-Type: %s\r\n"
                       "Transfer-Encoding: chunked\r\n"
                       "X-Request-Id: req_mock\r\n"
                       "%s"
                       "\r\n",
                       response->status, ev_mock_reason(response->status),
                       response->content_type ? response->content_type
                                              : "application/json",
                       response->extra_headers ? response->extra_headers : "");
        if (ev_mock_send_str(client, head) != 0) {
            return;
        }
        for (size_t i = 0; i < response->piece_count; i++) {
            char size_line[32];
            size_t len = strlen(response->pieces[i]);
            (void)snprintf(size_line, sizeof(size_line), "%zx\r\n", len);
            if (ev_mock_send_str(client, size_line) != 0 ||
                ev_mock_send_all(client, response->pieces[i], len) != 0 ||
                ev_mock_send_str(client, "\r\n") != 0) {
                return;
            }
            ev_mock_sleep(response->delay_ms);
        }
        (void)ev_mock_send_str(client, "0\r\n\r\n");
        return;
    }

    if (response->truncate_after > 0) {
        /*
         * Promise the whole body in Content-Length, then send part of it and
         * close. That is what an upstream dying mid-turn looks like, and the
         * client must report it rather than treat a short read as the end.
         */
        (void)snprintf(head, sizeof(head),
                       "HTTP/1.1 %d %s\r\n"
                       "Content-Type: %s\r\n"
                       "Content-Length: %zu\r\n"
                       "X-Request-Id: req_mock\r\n"
                       "%s"
                       "\r\n",
                       response->status, ev_mock_reason(response->status),
                       response->content_type ? response->content_type
                                              : "application/json",
                       body_len,
                       response->extra_headers ? response->extra_headers : "");
        if (ev_mock_send_str(client, head) != 0) {
            return;
        }
        if (response->piece_count > 0) {
            size_t send_len = response->truncate_after < body_len
                                  ? response->truncate_after
                                  : body_len;
            (void)ev_mock_send_all(client, response->pieces[0], send_len);
        }
        return;
    }

    (void)snprintf(head, sizeof(head),
                   "HTTP/1.1 %d %s\r\n"
                   "Content-Type: %s\r\n"
                   "Content-Length: %zu\r\n"
                   "X-Request-Id: req_mock\r\n"
                   "%s"
                   "\r\n",
                   response->status, ev_mock_reason(response->status),
                   response->content_type ? response->content_type
                                          : "application/json",
                   body_len,
                   response->extra_headers ? response->extra_headers : "");
    if (ev_mock_send_str(client, head) != 0) {
        return;
    }
    for (size_t i = 0; i < response->piece_count; i++) {
        if (ev_mock_send_all(client, response->pieces[i],
                             strlen(response->pieces[i])) != 0) {
            return;
        }
    }
}

/* --------------------------------------------------------------- serving */

/** Read one request. Returns 0 on success. */
static int ev_mock_read_request(ev_socket client, ev_mock_request *out)
{
    char buffer[65536];
    size_t filled = 0;
    const char *header_end = NULL;

    while (filled + 1 < sizeof(buffer)) {
#if defined(_WIN32)
        int got = recv(client, buffer + filled, (int)(sizeof(buffer) - filled - 1), 0);
#else
        ssize_t got = recv(client, buffer + filled, sizeof(buffer) - filled - 1, 0);
#endif
        if (got <= 0) {
            return -1;
        }
        filled += (size_t)got;
        buffer[filled] = '\0';
        header_end = strstr(buffer, "\r\n\r\n");
        if (header_end) {
            break;
        }
    }
    if (!header_end) {
        return -1;
    }

    size_t header_len = (size_t)(header_end - buffer) + 4;

    /* Request line: METHOD SP TARGET SP VERSION */
    const char *first_space = strchr(buffer, ' ');
    if (!first_space) {
        return -1;
    }
    const char *second_space = strchr(first_space + 1, ' ');
    if (!second_space) {
        return -1;
    }
    out->method = (char *)malloc((size_t)(first_space - buffer) + 1);
    out->target = (char *)malloc((size_t)(second_space - first_space - 1) + 1);
    if (!out->method || !out->target) {
        return -1;
    }
    memcpy(out->method, buffer, (size_t)(first_space - buffer));
    out->method[first_space - buffer] = '\0';
    memcpy(out->target, first_space + 1, (size_t)(second_space - first_space - 1));
    out->target[second_space - first_space - 1] = '\0';

    /* The header block, from after the request line to the blank line. */
    const char *headers_start = strstr(buffer, "\r\n");
    headers_start = headers_start ? headers_start + 2 : buffer;
    size_t headers_len = (size_t)(header_end - headers_start) + 2;
    out->headers = (char *)malloc(headers_len + 1);
    if (!out->headers) {
        return -1;
    }
    memcpy(out->headers, headers_start, headers_len);
    out->headers[headers_len] = '\0';

    size_t content_length = 0;
    char *length_header = ev_mock_header(out, "Content-Length");
    if (length_header) {
        content_length = (size_t)strtoul(length_header, NULL, 10);
        free(length_header);
    }

    out->body_len = 0;
    out->body = (char *)malloc(content_length + 1);
    if (!out->body) {
        return -1;
    }
    size_t already = filled - header_len;
    if (already > content_length) {
        already = content_length;
    }
    memcpy(out->body, buffer + header_len, already);
    out->body_len = already;
    while (out->body_len < content_length) {
#if defined(_WIN32)
        int got = recv(client, out->body + out->body_len,
                       (int)(content_length - out->body_len), 0);
#else
        ssize_t got = recv(client, out->body + out->body_len,
                           content_length - out->body_len, 0);
#endif
        if (got <= 0) {
            break;
        }
        out->body_len += (size_t)got;
    }
    out->body[out->body_len] = '\0';
    return 0;
}

static void ev_mock_serve_one(ev_mock_t *mock, ev_socket client)
{
    ev_mock_request request;
    memset(&request, 0, sizeof(request));
    if (ev_mock_read_request(client, &request) != 0) {
        free(request.method);
        free(request.target);
        free(request.headers);
        free(request.body);
        return;
    }

    ev_mock_lock(mock);
    ev_mock_response fallback;
    const ev_mock_response *response = NULL;
    if (mock->request_count < EV_MOCK_MAX_REQUESTS) {
        mock->requests[mock->request_count++] = request;
    } else {
        free(request.method);
        free(request.target);
        free(request.headers);
        free(request.body);
    }
    if (mock->served < mock->response_count) {
        response = &mock->responses[mock->served++];
    } else {
        /*
         * An unscripted request is a test bug, and answering it with a 200
         * would hide that. 599 is outside every range the SDK treats as
         * meaningful, so it shows up as itself.
         */
        /* Writable arrays, not literals: the response struct owns char * and
         * casting away const to fill it would be a lie about ownership. */
        static char fallback_type[] = "application/json";
        static char fallback_body[] =
            "{\"error\":\"mock gateway: no scripted response\"}";
        memset(&fallback, 0, sizeof(fallback));
        fallback.status = 599;
        fallback.content_type = fallback_type;
        fallback.pieces[0] = fallback_body;
        fallback.piece_count = 1;
        response = &fallback;
    }
    ev_mock_response local = *response;
    ev_mock_unlock(mock);

    ev_mock_write_response(client, &local);
}

#if defined(_WIN32)
static DWORD WINAPI ev_mock_loop(LPVOID argument)
#else
static void *ev_mock_loop(void *argument)
#endif
{
    ev_mock_t *mock = (ev_mock_t *)argument;
    while (!mock->stopping) {
        ev_socket client = accept(mock->listener, NULL, NULL);
        if (client == EV_INVALID_SOCKET) {
            if (mock->stopping) {
                break;
            }
            /*
             * Retry only the errors that are genuinely transient. Looping on
             * a permanent one spins a core and leaves every test to fail as a
             * timeout with nothing to read -- which is exactly how this was
             * first mis-diagnosed as an SDK fault.
             */
#if defined(_WIN32)
            int code = ev_socket_errno;
            if (code == WSAEINTR || code == WSAECONNRESET) {
                continue;
            }
#else
            int code = ev_socket_errno;
            if (code == EINTR || code == ECONNABORTED || code == EAGAIN ||
                code == EWOULDBLOCK) {
                continue;
            }
#endif
            fprintf(stderr, "mock gateway: accept failed (errno %d), stopping\n",
                    code);
            fflush(stderr);
            mock->accept_failed = 1;
            break;
        }
        if (mock->stopping) {
            /* The wake-up connection from ev_mock_stop, which sends nothing. */
            ev_close_socket(client);
            break;
        }
        /*
         * A read timeout so a test that scripts the wrong thing fails instead
         * of hanging a CI job.
         */
#if defined(_WIN32)
        DWORD timeout_ms = 10000;
        (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms,
                         sizeof(timeout_ms));
#else
        struct timeval read_timeout;
        read_timeout.tv_sec = 10;
        read_timeout.tv_usec = 0;
        (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &read_timeout,
                         sizeof(read_timeout));
#  if defined(SO_NOSIGPIPE)
        /* macOS and the older BSDs: the per-socket equivalent of the
         * MSG_NOSIGNAL used in ev_mock_send_all. */
        int nosigpipe = 1;
        (void)setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe,
                         sizeof(nosigpipe));
#  endif
#endif
        /*
         * One request per connection, then close. The SDK's keep-alive is
         * libcurl's business and is not what these tests are about; closing
         * keeps the server to a single state machine.
         */
        ev_mock_serve_one(mock, client);
        ev_close_socket(client);
    }
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------- lifecycle */

/**
 * The address the test server binds.
 *
 * 127.0.0.1 everywhere, except where the environment makes that address
 * unusable. On WSL2 with `networkingMode=mirrored`, an `ip rule` at priority 1
 * sends traffic for exactly 127.0.0.1 to `lookup 127`, whose single route is
 *
 *     127.0.0.1 via 169.254.73.152 dev loopback0 onlink
 *
 * and the whole of 127.0.0.0/8 is handed to the WINDOWS host's loopback
 * rather than delivered by the Linux kernel's `local` table. A port reaches a
 * Linux listener only if WSL mirrored it to Windows, which happens for a
 * wildcard bind but NOT for a bind to a specific 127.x address. For an
 * unmirrored port Windows has nothing listening, and because the Hyper-V
 * firewall's DefaultInboundAction is Block the SYN is dropped, so the
 * connection TIMES OUT rather than being refused.
 *
 * Measured on this host: binding 127.0.0.1, 127.0.0.2 and 127.0.0.7 all time
 * out, while 10.255.255.254 -- the WSL host alias, present on `lo` and never
 * on eth1 -- round-trips in under a millisecond. So
 * EVENTIUM_TEST_BIND_ADDR=10.255.255.254 is a complete workaround that
 * exposes nothing beyond the machine and needs no configuration, no firewall
 * change and no WSL restart.
 *
 * The default stays 127.0.0.1, which is correct on Linux CI, macOS and
 * Windows; only this one environment needs the override.
 */
static const char *ev_mock_bind_address(void)
{
    const char *configured = getenv("EVENTIUM_TEST_BIND_ADDR");
    return (configured && *configured) ? configured : "127.0.0.1";
}

/**
 * Prove the listener can actually be reached before any test depends on it.
 *
 * Without this, an unreachable loopback turns every network test into a
 * timeout with an empty request log, which reads exactly like a broken client.
 * Diagnosing that cost hours once; the check costs milliseconds.
 */
static int ev_mock_self_check(const char *host, unsigned port)
{
    ev_socket probe = socket(AF_INET, SOCK_STREAM, 0);
    if (probe == EV_INVALID_SOCKET) {
        return -1;
    }
#if defined(_WIN32)
    DWORD timeout_ms = 1500;
    (void)setsockopt(probe, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout_ms,
                     sizeof(timeout_ms));
#else
    struct timeval timeout;
    timeout.tv_sec = 1;
    timeout.tv_usec = 500000;
    (void)setsockopt(probe, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif
    struct sockaddr_in target;
    memset(&target, 0, sizeof(target));
    target.sin_family = AF_INET;
    target.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &target.sin_addr) != 1) {
        ev_close_socket(probe);
        return -1;
    }
    int rc = connect(probe, (struct sockaddr *)&target, sizeof(target));
    ev_close_socket(probe);
    return rc == 0 ? 0 : -1;
}

ev_mock_t *ev_mock_start(void)
{
#if defined(_WIN32)
    static int winsock_ready = 0;
    if (!winsock_ready) {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            return NULL;
        }
        winsock_ready = 1;
    }
#endif
    ev_mock_t *mock = (ev_mock_t *)calloc(1, sizeof(*mock));
    if (!mock) {
        return NULL;
    }
    mock->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (mock->listener == EV_INVALID_SOCKET) {
        free(mock);
        return NULL;
    }
    const char *host = ev_mock_bind_address();
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        fprintf(stderr, "mock gateway: EVENTIUM_TEST_BIND_ADDR=\"%s\" is not an "
                        "IPv4 address\n", host);
        ev_close_socket(mock->listener);
        free(mock);
        return NULL;
    }
    address.sin_port = 0;       /* let the kernel choose a free port */
    if (bind(mock->listener, (struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(mock->listener, 16) != 0) {
        fprintf(stderr, "mock gateway: could not listen on %s (errno %d)\n", host,
                ev_socket_errno);
        ev_close_socket(mock->listener);
        free(mock);
        return NULL;
    }
#if defined(_WIN32)
    int length = (int)sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    if (getsockname(mock->listener, (struct sockaddr *)&address, &length) != 0) {
        ev_close_socket(mock->listener);
        free(mock);
        return NULL;
    }
    unsigned port = (unsigned)ntohs(address.sin_port);
    (void)snprintf(mock->base_url, sizeof(mock->base_url), "http://%s:%u", host,
                   port);

#if defined(_WIN32)
    InitializeCriticalSection(&mock->lock);
    mock->thread = CreateThread(NULL, 0, ev_mock_loop, mock, 0, NULL);
    if (!mock->thread) {
        DeleteCriticalSection(&mock->lock);
        ev_close_socket(mock->listener);
        free(mock);
        return NULL;
    }
#else
    if (pthread_mutex_init(&mock->lock, NULL) != 0 ||
        pthread_create(&mock->thread, NULL, ev_mock_loop, mock) != 0) {
        ev_close_socket(mock->listener);
        free(mock);
        return NULL;
    }
#endif

    if (ev_mock_self_check(host, port) != 0) {
        fprintf(stderr,
                "mock gateway: listening on %s:%u but a connection to it did not\n"
                "  complete. The listener is bound (check `ss -ltnp`), so this is\n"
                "  the environment, not the SDK.\n"
                "  On WSL2 with networkingMode=mirrored, `ip rule` priority 1 hands\n"
                "  127.0.0.0/8 to the Windows host through the synthetic loopback0\n"
                "  device; an unmirrored port has nothing listening there and the\n"
                "  Hyper-V firewall drops the SYN.\n"
                "  Re-run with EVENTIUM_TEST_BIND_ADDR=10.255.255.254 (on lo, never\n"
                "  on eth1, so nothing off-box can reach it).\n",
                host, port);
        fflush(stderr);
        ev_mock_stop(mock);
        return NULL;
    }
    /* The self-check connection is accepted and then discarded by the loop,
     * so clear it from the record before any test inspects it. */
    ev_mock_reset(mock);
    return mock;
}

void ev_mock_stop(ev_mock_t *mock)
{
    if (!mock) {
        return;
    }
    mock->stopping = 1;
    /*
     * Closing the listener does NOT reliably wake a blocked accept() on
     * Linux, so make one connection to the port instead. The loop sees
     * `stopping` and leaves without reading it.
     */
    {
        unsigned port = 0;
        const char *colon = strrchr(mock->base_url, ':');
        if (colon) {
            port = (unsigned)strtoul(colon + 1, NULL, 10);
        }
        ev_socket waker = socket(AF_INET, SOCK_STREAM, 0);
        if (waker != EV_INVALID_SOCKET) {
            struct sockaddr_in target;
            memset(&target, 0, sizeof(target));
            target.sin_family = AF_INET;
            target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            target.sin_port = htons((unsigned short)port);
            (void)connect(waker, (struct sockaddr *)&target, sizeof(target));
            ev_close_socket(waker);
        }
    }
#if defined(_WIN32)
    WaitForSingleObject(mock->thread, 2000);
    CloseHandle(mock->thread);
    DeleteCriticalSection(&mock->lock);
#else
    pthread_join(mock->thread, NULL);
    pthread_mutex_destroy(&mock->lock);
#endif
    ev_close_socket(mock->listener);
    /* reset() takes the lock, which is already destroyed, so clear directly. */
    for (size_t i = 0; i < mock->request_count; i++) {
        free(mock->requests[i].method);
        free(mock->requests[i].target);
        free(mock->requests[i].headers);
        free(mock->requests[i].body);
    }
    for (size_t i = 0; i < mock->response_count; i++) {
        free(mock->responses[i].content_type);
        free(mock->responses[i].extra_headers);
        for (size_t p = 0; p < mock->responses[i].piece_count; p++) {
            free(mock->responses[i].pieces[p]);
        }
    }
    free(mock);
}

const char *ev_mock_base_url(const ev_mock_t *mock)
{
    return mock ? mock->base_url : "";
}

/* ---------------------------------------------------------------- queueing */

static void ev_mock_queue(ev_mock_t *mock, int status, const char *content_type,
                          const char *const *pieces, size_t piece_count,
                          const char *extra_headers, bool chunked, int delay_ms,
                          size_t truncate_after)
{
    ev_mock_lock(mock);
    if (mock->response_count < EV_MOCK_MAX_RESPONSES) {
        ev_mock_response *slot = &mock->responses[mock->response_count++];
        memset(slot, 0, sizeof(*slot));
        slot->status = status;
        slot->content_type = ev_mock_strdup(content_type ? content_type
                                                         : "application/json");
        slot->extra_headers = ev_mock_strdup(extra_headers);
        slot->chunked = chunked;
        slot->delay_ms = delay_ms;
        slot->truncate_after = truncate_after;
        size_t limit = piece_count < EV_MOCK_MAX_PIECES ? piece_count
                                                        : EV_MOCK_MAX_PIECES;
        for (size_t i = 0; i < limit; i++) {
            slot->pieces[i] = ev_mock_strdup(pieces[i] ? pieces[i] : "");
        }
        slot->piece_count = limit;
    }
    ev_mock_unlock(mock);
}

void ev_mock_push(ev_mock_t *mock, int status, const char *content_type,
                  const char *body, const char *extra_headers)
{
    const char *pieces[1];
    pieces[0] = body ? body : "";
    ev_mock_queue(mock, status, content_type, pieces, 1, extra_headers, false, 0, 0);
}

void ev_mock_push_chunked(ev_mock_t *mock, int status, const char *content_type,
                          const char *const *pieces, size_t piece_count,
                          int delay_ms)
{
    ev_mock_queue(mock, status, content_type, pieces, piece_count, NULL, true,
                  delay_ms, 0);
}

void ev_mock_push_truncated(ev_mock_t *mock, int status, const char *content_type,
                            const char *body, size_t bytes)
{
    const char *pieces[1];
    pieces[0] = body ? body : "";
    ev_mock_queue(mock, status, content_type, pieces, 1, NULL, false, 0,
                  bytes == 0 ? 1 : bytes);
}

/* -------------------------------------------------------------- inspection */

size_t ev_mock_request_count(const ev_mock_t *mock)
{
    return mock ? mock->request_count : 0;
}

const ev_mock_request *ev_mock_request_at(const ev_mock_t *mock, size_t index)
{
    if (!mock || index >= mock->request_count) {
        return NULL;
    }
    return &mock->requests[index];
}

const ev_mock_request *ev_mock_last(const ev_mock_t *mock)
{
    if (!mock || mock->request_count == 0) {
        return NULL;
    }
    return &mock->requests[mock->request_count - 1];
}

char *ev_mock_header(const ev_mock_request *request, const char *name)
{
    if (!request || !request->headers || !name) {
        return NULL;
    }
    size_t name_len = strlen(name);
    const char *at = request->headers;
    while (*at) {
        const char *line_end = strstr(at, "\r\n");
        if (!line_end) {
            break;
        }
        size_t line_len = (size_t)(line_end - at);
        if (line_len > name_len && at[name_len] == ':') {
            bool matches = true;
            for (size_t i = 0; i < name_len; i++) {
                char a = at[i];
                char b = name[i];
                if (a >= 'A' && a <= 'Z') {
                    a = (char)(a - 'A' + 'a');
                }
                if (b >= 'A' && b <= 'Z') {
                    b = (char)(b - 'A' + 'a');
                }
                if (a != b) {
                    matches = false;
                    break;
                }
            }
            if (matches) {
                const char *value = at + name_len + 1;
                while (value < line_end && (*value == ' ' || *value == '\t')) {
                    value++;
                }
                size_t value_len = (size_t)(line_end - value);
                char *copy = (char *)malloc(value_len + 1);
                if (copy) {
                    memcpy(copy, value, value_len);
                    copy[value_len] = '\0';
                }
                return copy;
            }
        }
        at = line_end + 2;
    }
    return NULL;
}

void ev_mock_reset(ev_mock_t *mock)
{
    if (!mock) {
        return;
    }
    ev_mock_lock(mock);
    for (size_t i = 0; i < mock->request_count; i++) {
        free(mock->requests[i].method);
        free(mock->requests[i].target);
        free(mock->requests[i].headers);
        free(mock->requests[i].body);
    }
    memset(mock->requests, 0, sizeof(mock->requests));
    mock->request_count = 0;
    for (size_t i = 0; i < mock->response_count; i++) {
        free(mock->responses[i].content_type);
        free(mock->responses[i].extra_headers);
        for (size_t p = 0; p < mock->responses[i].piece_count; p++) {
            free(mock->responses[i].pieces[p]);
        }
    }
    memset(mock->responses, 0, sizeof(mock->responses));
    mock->response_count = 0;
    mock->served = 0;
    ev_mock_unlock(mock);
}
