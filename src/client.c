/*
 * Transport, the request loop, retries and redirects.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * libcurl is the HTTP and TLS layer. The alternative -- binding OpenSSL,
 * Schannel and Secure Transport and writing HTTP/1.1 by hand -- would be the
 * largest CVE surface in the whole SDK programme for no gain, so the choice
 * is deliberate and recorded in sdk/MULTI-LANGUAGE-PROGRAM.md.
 *
 * This file owns four things that are easy to get subtly wrong and should
 * exist exactly once:
 *
 *   1. credential placement -- a header, never a query string;
 *   2. error translation -- every non-2xx becomes a typed error;
 *   3. retries -- bounded, jittered, refused for non-idempotent methods;
 *   4. redirects -- off by default, never followed cross-origin.
 */

#include "internal.h"

#include <curl/curl.h>

/* ----------------------------------------------------------------- pool */

/*
 * One reusable easy handle per client, behind a mutex.
 *
 * A fresh handle per request throws away the connection and the TLS session,
 * which triples latency on a chatty client. Reusing one makes the client
 * serialise concurrent calls rather than run them in parallel, which the
 * header documents: a client is SAFE from several threads, not FAST from
 * them. A caller who wants parallelism creates one client per worker, which
 * is cheap.
 */
typedef struct {
    CURL *handle;
#if defined(_WIN32)
    void *lock;         /* CRITICAL_SECTION * */
#else
    void *lock;         /* pthread_mutex_t * */
#endif
} ev_pool;

#if defined(_WIN32)
#  include <windows.h>
static void *ev_lock_new(void)
{
    CRITICAL_SECTION *cs = (CRITICAL_SECTION *)malloc(sizeof(*cs));
    if (cs) {
        InitializeCriticalSection(cs);
    }
    return cs;
}
static void ev_lock_free(void *lock)
{
    if (lock) {
        DeleteCriticalSection((CRITICAL_SECTION *)lock);
        free(lock);
    }
}
static void ev_lock_acquire(void *lock) { EnterCriticalSection((CRITICAL_SECTION *)lock); }
static void ev_lock_release(void *lock) { LeaveCriticalSection((CRITICAL_SECTION *)lock); }
#else
#  include <pthread.h>
static void *ev_lock_new(void)
{
    pthread_mutex_t *mutex = (pthread_mutex_t *)malloc(sizeof(*mutex));
    if (mutex && pthread_mutex_init(mutex, NULL) != 0) {
        free(mutex);
        return NULL;
    }
    return mutex;
}
static void ev_lock_free(void *lock)
{
    if (lock) {
        pthread_mutex_destroy((pthread_mutex_t *)lock);
        free(lock);
    }
}
static void ev_lock_acquire(void *lock) { pthread_mutex_lock((pthread_mutex_t *)lock); }
static void ev_lock_release(void *lock) { pthread_mutex_unlock((pthread_mutex_t *)lock); }
#endif

/* --------------------------------------------------------------- global */

static int ev_global_ready = 0;

eventium_status eventium_global_init(eventium_error_t **error)
{
    if (ev_global_ready) {
        return EVENTIUM_OK;
    }
    CURLcode rc = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (rc != CURLE_OK) {
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "TLS_INIT_FAILED",
                        "could not initialise the TLS backend: %s",
                        curl_easy_strerror(rc));
    }
    ev_global_ready = 1;
    return EVENTIUM_OK;
}

void eventium_global_cleanup(void)
{
    if (ev_global_ready) {
        curl_global_cleanup();
        ev_global_ready = 0;
    }
}

/* -------------------------------------------------------------- response */

void ev_response_init(ev_response *response)
{
    response->http_status = 0;
    ev_buf_init(&response->body);
    response->request_id = NULL;
    response->retry_after = NULL;
    response->location = NULL;
}

void ev_response_reset(ev_response *response)
{
    ev_buf_reset(&response->body);
    free(response->request_id);
    free(response->retry_after);
    free(response->location);
    response->request_id = NULL;
    response->retry_after = NULL;
    response->location = NULL;
    response->http_status = 0;
}

/* ------------------------------------------------------------- callbacks */

typedef struct {
    ev_buf *body;
    size_t limit;
    bool overflowed;
} ev_sink;

static size_t ev_write_body(char *data, size_t size, size_t count, void *user_data)
{
    ev_sink *sink = (ev_sink *)user_data;
    size_t total = size * count;
    if (sink->body->len + total > sink->limit) {
        /* Returning short tells libcurl to abort. Without a cap, a hostile or
         * broken upstream can exhaust memory through a response body. */
        sink->overflowed = true;
        return 0;
    }
    if (ev_buf_append(sink->body, data, total) != 0) {
        return 0;
    }
    return total;
}

static size_t ev_write_header(char *data, size_t size, size_t count, void *user_data)
{
    ev_response *response = (ev_response *)user_data;
    size_t total = size * count;
    const char *colon = memchr(data, ':', total);
    if (!colon) {
        return total;
    }
    size_t name_len = (size_t)(colon - data);
    char *name = ev_strndup(data, name_len);
    char *value = ev_strndup(colon + 1, total - name_len - 1);
    if (name && value) {
        ev_trim(value);
        char **slot = NULL;
        if (ev_str_eq_ci(name, "x-request-id")) {
            slot = &response->request_id;
        } else if (ev_str_eq_ci(name, "retry-after")) {
            slot = &response->retry_after;
        } else if (ev_str_eq_ci(name, "location")) {
            slot = &response->location;
        }
        if (slot) {
            free(*slot);
            *slot = value;
            value = NULL;
        }
    }
    free(name);
    free(value);
    return total;
}

typedef struct {
    eventium_cancel_fn fn;
    void *user_data;
} ev_cancel_ctx;

static int ev_progress(void *user_data, curl_off_t dltotal, curl_off_t dlnow,
                       curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    ev_cancel_ctx *ctx = (ev_cancel_ctx *)user_data;
    return (ctx && ctx->fn) ? ctx->fn(ctx->user_data) : 0;
}

/* ------------------------------------------------------------------- url */

char *ev_build_url(const char *base_url, const eventium_request_t *request)
{
    ev_buf url;
    ev_buf_init(&url);
    if (ev_buf_append_str(&url, base_url) != 0) {
        ev_buf_reset(&url);
        return NULL;
    }
    if (request->path[0] != '/' && ev_buf_append_char(&url, '/') != 0) {
        ev_buf_reset(&url);
        return NULL;
    }
    if (ev_buf_append_str(&url, request->path) != 0) {
        ev_buf_reset(&url);
        return NULL;
    }
    for (size_t i = 0; i < request->query_count; i++) {
        char *name = ev_percent_encode(request->query[i].name);
        char *value = ev_percent_encode(request->query[i].value);
        int rc = -1;
        if (name && value) {
            rc = ev_buf_append_char(&url, i == 0 ? '?' : '&');
            if (rc == 0) rc = ev_buf_append_str(&url, name);
            if (rc == 0) rc = ev_buf_append_char(&url, '=');
            if (rc == 0) rc = ev_buf_append_str(&url, value);
        }
        free(name);
        free(value);
        if (rc != 0) {
            ev_buf_reset(&url);
            return NULL;
        }
    }
    return ev_buf_release(&url);
}

/** Whether two absolute URLs share a scheme, host and port. */
static bool ev_same_origin(const char *a, const char *b)
{
    if (!a || !b) {
        return false;
    }
    const char *sep_a = strstr(a, "://");
    const char *sep_b = strstr(b, "://");
    if (!sep_a || !sep_b) {
        return false;
    }
    size_t scheme_a = (size_t)(sep_a - a);
    size_t scheme_b = (size_t)(sep_b - b);
    if (scheme_a != scheme_b ||
        strncmp(a, b, scheme_a) != 0) {
        return false;
    }
    const char *host_a = sep_a + 3;
    const char *host_b = sep_b + 3;
    size_t len_a = strcspn(host_a, "/?#");
    size_t len_b = strcspn(host_b, "/?#");
    return len_a == len_b && strncmp(host_a, host_b, len_a) == 0;
}

/* ------------------------------------------------------------- transport */

/* Declared in internal.h, because stream.c must send the same headers. */
struct curl_slist *ev_build_headers(const eventium_client_t *client,
                                           const eventium_request_t *request,
                                           const char *accept,
                                           const char *idempotency_key,
                                           bool *out_of_memory)
{
    struct curl_slist *list = NULL;
    ev_buf line;
    *out_of_memory = false;

#define EV_ADD(fmt, ...)                                                     \
    do {                                                                     \
        ev_buf_init(&line);                                                  \
        if (ev_buf_printf(&line, (fmt), __VA_ARGS__) != 0) {                 \
            ev_buf_reset(&line);                                             \
            goto oom;                                                        \
        }                                                                    \
        struct curl_slist *next = curl_slist_append(list, line.data);        \
        ev_buf_reset(&line);                                                 \
        if (!next) {                                                         \
            goto oom;                                                        \
        }                                                                    \
        list = next;                                                         \
    } while (0)

    EV_ADD("Accept: %s", accept);
    EV_ADD("User-Agent: libeventium/%s (%s)", EVENTIUM_VERSION_STRING,
           curl_version());

    for (size_t i = 0; i < client->config->header_count; i++) {
        EV_ADD("%s: %s", client->config->headers[i].name,
               client->config->headers[i].value);
    }
    /* The credential is a header, never a query string: a key in a URL lands
     * in access logs, proxy logs and referrers. */
    if (client->config->api_key) {
        EV_ADD("X-Api-Key: %s", client->config->api_key);
    } else if (client->config->bearer_token) {
        EV_ADD("Authorization: Bearer %s", client->config->bearer_token);
    }
    if (request->body) {
        EV_ADD("Content-Type: %s", "application/json");
    }
    /*
     * Sent on EVERY unsafe request, not only on the operations the published
     * contract marks it required for.
     *
     * Measured against the deployed service on 2026-12-11:
     *
     *   POST /api/chat/threads  without it -> 422 VALIDATION_FAILED,
     *                                        details.field "Idempotency-Key"
     *                           with it    -> 201, thread created
     *
     * The contract declares the header required on five operations. The
     * server enforces considerably more: IdempotencyService.claim takes
     * required=True by default and is called from about fifty non-test sites,
     * exactly one of which opts out. An SDK that implemented the contract
     * perfectly would therefore still omit the header on roughly twenty-five
     * server-enforced paths, and would break again the day a twenty-sixth
     * appeared. The product's own web client does not consult the contract
     * either -- it sets the header on every non-GET/HEAD request -- and that
     * is the behaviour copied here.
     *
     * `idempotency_key` is already the effective value: the caller's if they
     * set one, otherwise minted once per logical call by the layer above, so
     * that every attempt of one call carries the same value. It deliberately
     * does NOT feed the retry predicates; see this function's declaration in
     * internal.h for why that separation is load-bearing.
     */
    if (idempotency_key && *idempotency_key) {
        EV_ADD("Idempotency-Key: %s", idempotency_key);
    }
    if (request->request_id) {
        /* The gateway echoes X-Request-ID into error envelopes, which is how
         * a caller correlates a failure with their own logs. */
        EV_ADD("X-Request-ID: %s", request->request_id);
    }
    for (size_t i = 0; i < request->header_count; i++) {
        EV_ADD("%s: %s", request->headers[i].name, request->headers[i].value);
    }
    /* Suppress curl's default "Expect: 100-continue" on large bodies: the
     * gateway does not use it and it costs a round trip. */
    struct curl_slist *final = curl_slist_append(list, "Expect:");
    if (!final) {
        goto oom;
    }
    return final;

#undef EV_ADD

oom:
    curl_slist_free_all(list);
    *out_of_memory = true;
    return NULL;
}

/** Log the outbound request with every credential redacted. */
static void ev_log_request(const eventium_client_t *client, const char *method,
                           const char *url, const eventium_request_t *request)
{
    const eventium_config_t *config = client->config;
    if (!config->log_fn || config->log_level < EVENTIUM_LOG_DEBUG) {
        return;
    }
    char *masked = NULL;
    const char *which = "none";
    if (config->api_key) {
        masked = ev_mask(config->api_key);
        which = "X-Api-Key";
    } else if (config->bearer_token) {
        masked = ev_mask(config->bearer_token);
        which = "Authorization";
    }
    ev_log(config, EVENTIUM_LOG_DEBUG,
           "eventium request method=%s url=%s credential=%s:%s body_bytes=%zu",
           method, url, which, masked ? masked : "[REDACTED]",
           request->body ? strlen(request->body) : (size_t)0);
    free(masked);
}

eventium_status ev_transport_perform(eventium_client_t *client, const char *url,
                                     const eventium_request_t *request,
                                     const char *accept,
                                     const char *idempotency_key,
                                     ev_response *out,
                                     eventium_error_t **error)
{
    ev_pool *pool = (ev_pool *)client->pool;
    bool out_of_memory = false;
    struct curl_slist *headers = ev_build_headers(client, request, accept,
                                                  idempotency_key, &out_of_memory);
    if (out_of_memory) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building request headers");
    }

    ev_sink sink;
    sink.body = &out->body;
    sink.limit = EV_MAX_RESPONSE_BYTES;
    sink.overflowed = false;

    ev_cancel_ctx cancel;
    cancel.fn = request->cancel_fn;
    cancel.user_data = request->cancel_user_data;

    ev_lock_acquire(pool->lock);
    CURL *handle = pool->handle;
    curl_easy_reset(handle);

    curl_easy_setopt(handle, CURLOPT_URL, url);
    curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, request->method);
    curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, ev_write_body);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, ev_write_header);
    curl_easy_setopt(handle, CURLOPT_HEADERDATA, out);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS,
                     (long)client->config->connect_timeout_ms);
    curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, (long)client->config->request_timeout_ms);
    /* Redirects are decided in this file so a cross-origin hop cannot carry
     * the credential; libcurl must not follow them on its own. */
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_ACCEPT_ENCODING, "");
    /* Verification on, explicitly. It is already the default, but stating it
     * in a security-relevant client is worth the two lines - and there is
     * deliberately no option to turn it off. */
    curl_easy_setopt(handle, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(handle, CURLOPT_SSL_VERIFYHOST, 2L);
    if (request->body) {
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, request->body);
        curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE,
                         (curl_off_t)strlen(request->body));
    }
    if (request->cancel_fn) {
        curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, ev_progress);
        curl_easy_setopt(handle, CURLOPT_XFERINFODATA, &cancel);
    }

    ev_log_request(client, request->method, url, request);

    CURLcode rc = curl_easy_perform(handle);
    long http_status = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &http_status);
    ev_lock_release(pool->lock);
    curl_slist_free_all(headers);

    if (rc != CURLE_OK) {
        if (rc == CURLE_ABORTED_BY_CALLBACK) {
            if (sink.overflowed) {
                return ev_failf(error, EVENTIUM_ERR_RESPONSE, "RESPONSE_TOO_LARGE",
                                "%s %s returned more than %u bytes",
                                request->method, request->path, EV_MAX_RESPONSE_BYTES);
            }
            return ev_failf(error, EVENTIUM_ERR_CANCELLED, "CANCELLED",
                            "%s %s was cancelled by the caller",
                            request->method, request->path);
        }
        if (rc == CURLE_OPERATION_TIMEDOUT) {
            return ev_failf(error, EVENTIUM_ERR_TIMEOUT, "TIMEOUT",
                            "%s %s timed out: %s", request->method, request->path,
                            curl_easy_strerror(rc));
        }
        return ev_failf(error, EVENTIUM_ERR_CONNECTION, "CONNECTION_FAILED",
                        "%s %s failed before a response arrived: %s",
                        request->method, request->path, curl_easy_strerror(rc));
    }
    out->http_status = http_status;
    ev_log(client->config, EVENTIUM_LOG_DEBUG,
           "eventium response method=%s path=%s status=%ld request_id=%s",
           request->method, request->path, http_status,
           out->request_id ? out->request_id : "-");
    return EVENTIUM_OK;
}

/* ---------------------------------------------------------------- client */

eventium_status eventium_client_new(const eventium_config_t *config,
                                    eventium_client_t **out, eventium_error_t **error)
{
    if (!out) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_client_new requires an out pointer");
    }
    *out = NULL;
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_client_new requires a configuration");
    }
    if (!ev_global_ready) {
        eventium_status status = eventium_global_init(error);
        if (status != EVENTIUM_OK) {
            return status;
        }
    }
    eventium_client_t *client = (eventium_client_t *)calloc(1, sizeof(*client));
    if (!client) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory allocating a client");
    }
    /* The configuration is copied, so the caller may free theirs immediately
     * and reuse it for another client. */
    client->config = ev_config_clone(config);
    ev_pool *pool = (ev_pool *)calloc(1, sizeof(*pool));
    if (!client->config || !pool) {
        free(pool);
        eventium_client_free(client);
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory allocating a client");
    }
    pool->handle = curl_easy_init();
    pool->lock = ev_lock_new();
    if (!pool->handle || !pool->lock) {
        if (pool->handle) curl_easy_cleanup(pool->handle);
        ev_lock_free(pool->lock);
        free(pool);
        eventium_client_free(client);
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "TRANSPORT_INIT_FAILED",
                        "could not create an HTTP transport");
    }
    client->pool = pool;
    *out = client;
    return EVENTIUM_OK;
}

void eventium_client_free(eventium_client_t *client)
{
    if (!client) {
        return;
    }
    if (client->pool) {
        ev_pool *pool = (ev_pool *)client->pool;
        if (pool->handle) {
            curl_easy_cleanup(pool->handle);
        }
        ev_lock_free(pool->lock);
        free(pool);
    }
    eventium_config_free(client->config);
    free(client);
}

const char *eventium_client_base_url(const eventium_client_t *client)
{
    return (client && client->config && client->config->base_url)
               ? client->config->base_url : "";
}

bool eventium_client_is_authenticated(const eventium_client_t *client)
{
    return client && client->config &&
           (client->config->api_key || client->config->bearer_token);
}

/* --------------------------------------------------------------- request */

eventium_status eventium_request_new(const char *method, const char *path,
                                     eventium_request_t **out, eventium_error_t **error)
{
    if (!out) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_request_new requires an out pointer");
    }
    *out = NULL;
    if (!method || !*method || !path || !*path) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a request needs a method and a path");
    }
    eventium_request_t *request = (eventium_request_t *)calloc(1, sizeof(*request));
    if (!request) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory allocating a request");
    }
    request->method = ev_strdup(method);
    request->path = ev_strdup(path);
    if (!request->method || !request->path) {
        eventium_request_free(request);
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory allocating a request");
    }
    *out = request;
    return EVENTIUM_OK;
}

void eventium_request_free(eventium_request_t *request)
{
    if (!request) {
        return;
    }
    free(request->method);
    free(request->path);
    for (size_t i = 0; i < request->query_count; i++) {
        free(request->query[i].name);
        free(request->query[i].value);
    }
    free(request->query);
    free(request->body);
    for (size_t i = 0; i < request->header_count; i++) {
        free(request->headers[i].name);
        free(request->headers[i].value);
    }
    free(request->headers);
    free(request->idempotency_key);
    free(request->request_id);
    free(request);
}

eventium_status eventium_request_add_query(eventium_request_t *request, const char *name,
                                           const char *value, eventium_error_t **error)
{
    if (!request || !name || !*name || !value) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a query parameter needs a name and a value");
    }
    ev_query *grown = (ev_query *)realloc(request->query,
                                          (request->query_count + 1) * sizeof(ev_query));
    if (!grown) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory adding a query parameter");
    }
    request->query = grown;
    grown[request->query_count].name = ev_strdup(name);
    grown[request->query_count].value = ev_strdup(value);
    if (!grown[request->query_count].name || !grown[request->query_count].value) {
        free(grown[request->query_count].name);
        free(grown[request->query_count].value);
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory adding a query parameter");
    }
    request->query_count++;
    return EVENTIUM_OK;
}

eventium_status eventium_request_set_json_body(eventium_request_t *request,
                                               const char *json_text,
                                               eventium_error_t **error)
{
    if (!request) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a request is required");
    }
    char *copy = NULL;
    if (json_text) {
        copy = ev_strdup(json_text);
        if (!copy) {
            return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                            "out of memory setting a request body");
        }
    }
    free(request->body);
    request->body = copy;
    return EVENTIUM_OK;
}

eventium_status eventium_request_add_header(eventium_request_t *request, const char *name,
                                            const char *value, eventium_error_t **error)
{
    if (!request) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a request is required");
    }
    if (!name || !*name || !value) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a header needs a name and a value");
    }
    if (ev_str_eq_ci(name, "x-api-key") || ev_str_eq_ci(name, "authorization")) {
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "CREDENTIAL_AS_HEADER",
                        "set the credential on the configuration, not as the \"%s\" header",
                        name);
    }
    ev_header *grown = (ev_header *)realloc(
        request->headers, (request->header_count + 1) * sizeof(ev_header));
    if (!grown) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory adding a header");
    }
    request->headers = grown;
    grown[request->header_count].name = ev_strdup(name);
    grown[request->header_count].value = ev_strdup(value);
    if (!grown[request->header_count].name || !grown[request->header_count].value) {
        free(grown[request->header_count].name);
        free(grown[request->header_count].value);
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory adding a header");
    }
    request->header_count++;
    return EVENTIUM_OK;
}

eventium_status eventium_request_set_idempotency_key(eventium_request_t *request,
                                                     const char *key,
                                                     eventium_error_t **error)
{
    if (!request) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a request is required");
    }
    char *copy = key ? ev_strdup(key) : NULL;
    if (key && !copy) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory setting an idempotency key");
    }
    free(request->idempotency_key);
    request->idempotency_key = copy;
    return EVENTIUM_OK;
}

eventium_status eventium_request_set_request_id(eventium_request_t *request,
                                                const char *request_id,
                                                eventium_error_t **error)
{
    if (!request) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a request is required");
    }
    char *copy = request_id ? ev_strdup(request_id) : NULL;
    if (request_id && !copy) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory setting a request id");
    }
    free(request->request_id);
    request->request_id = copy;
    return EVENTIUM_OK;
}

eventium_status eventium_request_set_cancel(eventium_request_t *request,
                                            eventium_cancel_fn callback, void *user_data,
                                            eventium_error_t **error)
{
    if (!request) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a request is required");
    }
    request->cancel_fn = callback;
    request->cancel_user_data = user_data;
    return EVENTIUM_OK;
}

/* ------------------------------------------------------- the send loop */

/** The one place retries and redirects are decided. */
static eventium_status ev_send_attempts(eventium_client_t *client,
                                        const eventium_request_t *request,
                                        const char *accept,
                                        const char *idempotency_key,
                                        ev_response *response,
                                        eventium_error_t **error)
{
    char *url = ev_build_url(client->config->base_url, request);
    if (!url) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building a request URL");
    }
    int attempt = 0;
    int hops = 0;
    eventium_status status = EVENTIUM_OK;
    /*
     * Set when a redirect was refused for being cross-origin. Without it the
     * caller is told "this client does not follow that redirect", which is
     * actively misleading to someone who just enabled following.
     */
    bool refused_cross_origin = false;

    for (;;) {
        ev_response_reset(response);
        eventium_error_t *transport_error = NULL;
        status = ev_transport_perform(client, url, request, accept,
                                      idempotency_key, response,
                                      &transport_error);
        if (status != EVENTIUM_OK) {
            bool retryable_class = (status == EVENTIUM_ERR_CONNECTION ||
                                    status == EVENTIUM_ERR_TIMEOUT);
            if (retryable_class && attempt < client->config->max_retries &&
                ev_should_retry_connection(request->method, request->idempotency_key)) {
                long wait = ev_backoff_ms(client->config, attempt, -1.0);
                ev_log(client->config, EVENTIUM_LOG_INFO,
                       "eventium retry method=%s path=%s attempt=%d sleeping=%ldms "
                       "reason=%s",
                       request->method, request->path, attempt + 1, wait,
                       eventium_status_name(status));
                eventium_error_free(transport_error);
                ev_sleep_ms(wait);
                attempt++;
                continue;
            }
            free(url);
            return ev_fail(error, transport_error);
        }

        /* A redirect this client is willing to follow. */
        if (response->http_status >= 300 && response->http_status < 400 &&
            client->config->follow_redirects && response->location &&
            hops < EV_MAX_REDIRECTS) {
            char *target = NULL;
            if (strstr(response->location, "://")) {
                target = ev_strdup(response->location);
            } else {
                /* Resolve a relative Location against the origin. */
                const char *sep = strstr(url, "://");
                const char *host_start = sep ? sep + 3 : url;
                size_t origin_len = (size_t)(host_start - url) +
                                    strcspn(host_start, "/?#");
                ev_buf resolved;
                ev_buf_init(&resolved);
                (void)ev_buf_append(&resolved, url, origin_len);
                if (response->location[0] != '/') {
                    (void)ev_buf_append_char(&resolved, '/');
                }
                (void)ev_buf_append_str(&resolved, response->location);
                target = ev_buf_release(&resolved);
            }
            if (target && ev_same_origin(url, target)) {
                free(url);
                url = target;
                hops++;
                continue;
            }
            /*
             * Cross-origin, so it is NOT followed even though redirects are
             * enabled: the destination is chosen by the response, not by the
             * caller, and that is how an API key ends up in someone else's
             * access log.
             */
            ev_log(client->config, EVENTIUM_LOG_WARN,
                   "eventium refused a cross-origin redirect to %s while holding a "
                   "credential", response->location);
            free(target);
            refused_cross_origin = true;
        }

        if (refused_cross_origin) {
            eventium_status refusal = ev_failf(
                error, EVENTIUM_ERR_HTTP, "CROSS_ORIGIN_REDIRECT_REFUSED",
                "%s %s was redirected to a different origin (\"%s\") and this "
                "client will not follow it. Enabling redirects allows a hop within "
                "the same origin; it does not allow the response to choose where "
                "your credential is sent.",
                request->method, request->path,
                response->location ? response->location : "(no Location)");
            if (error && *error) {
                (*error)->http_status = (int)response->http_status;
            }
            free(url);
            return refusal;
        }

        if (response->http_status >= 300) {
            eventium_error_t *http_error = ev_error_from_response(
                (int)response->http_status, response->body.data, response->body.len,
                response->request_id, response->retry_after, response->location);
            if (!http_error) {
                free(url);
                return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                                "out of memory building an error");
            }
            if (attempt < client->config->max_retries &&
                ev_should_retry_status(http_error, request->method,
                                       request->idempotency_key)) {
                long wait = ev_backoff_ms(client->config, attempt,
                                          http_error->retry_after_seconds);
                ev_log(client->config, EVENTIUM_LOG_INFO,
                       "eventium retry method=%s path=%s attempt=%d sleeping=%ldms "
                       "reason=%s",
                       request->method, request->path, attempt + 1, wait,
                       http_error->code);
                eventium_error_free(http_error);
                ev_sleep_ms(wait);
                attempt++;
                continue;
            }
            free(url);
            return ev_fail(error, http_error);
        }

        free(url);
        return EVENTIUM_OK;
    }
}

/**
 * Mint the effective Idempotency-Key, then run the attempt loop.
 *
 * ONE key per LOGICAL CALL, not one per attempt. That is the whole point of
 * the header: a retried write carrying the same key is deduplicated by the
 * gateway rather than applied twice, so a fresh key per attempt would send
 * the SDK's own retry back to being a second create. It is minted here --
 * outside the loop in ev_send_attempts -- so the stability is structural
 * rather than something a reader has to verify by tracing the retry rule.
 *
 * The caller's key always wins. A key this SDK minted is one the caller never
 * saw, so they cannot deliberately re-send it across a process boundary; a
 * caller who needs a retry to be safe after a crash must pass their own, and
 * eventium_request_set_idempotency_key is how.
 *
 * WHEN NO CSPRNG IS AVAILABLE this proceeds WITHOUT the header rather than
 * failing the request. ev_uuid4 returns NULL only where the platform offers
 * no random source at all, and the alternative -- refusing every write on
 * such a host -- turns a degraded platform into an unusable SDK. The request
 * then reaches the gateway exactly as every release before 0.1.6 built it,
 * and the gateway's own 422 names the missing header, which is a better
 * diagnostic than anything invented here. It is logged, because silent
 * degradation is how this defect survived four releases in the first place.
 */
static eventium_status ev_send_internal(eventium_client_t *client,
                                        const eventium_request_t *request,
                                        const char *accept, ev_response *response,
                                        eventium_error_t **error)
{
    /*
     * A caller can also set the header the long way round, with
     * eventium_request_add_header("Idempotency-Key", ...) instead of the
     * setter. Those headers are appended AFTER this one in ev_build_headers,
     * so minting on top of one would send the header TWICE -- and the
     * gateway reads the first, which would be ours. The caller's deliberate
     * value would be silently overridden by a random one, which is worse
     * than either sending or not sending a key.
     *
     * This is only reachable because the header is now unconditional; before
     * 0.1.6 request->idempotency_key was NULL here and the caller's single
     * header went out alone.
     */
    bool caller_set_it_as_a_header = false;
    for (size_t i = 0; i < request->header_count; i++) {
        if (ev_str_eq_ci(request->headers[i].name, "Idempotency-Key")) {
            caller_set_it_as_a_header = true;
            break;
        }
    }

    char *minted = NULL;
    const char *effective = request->idempotency_key;
    if (!(effective && *effective) && !caller_set_it_as_a_header &&
        !ev_method_is_safe(request->method)) {
        minted = ev_uuid4();
        if (minted) {
            effective = minted;
        } else {
            ev_log(client->config, EVENTIUM_LOG_WARN,
                   "eventium no random source to mint an Idempotency-Key; "
                   "sending method=%s path=%s without one, which the gateway "
                   "refuses with 422 VALIDATION_FAILED on most write paths. "
                   "Pass one with eventium_request_set_idempotency_key.",
                   request->method, request->path);
            effective = NULL;
        }
    }
    eventium_status status = ev_send_attempts(client, request, accept, effective,
                                              response, error);
    free(minted);
    return status;
}

eventium_status eventium_send(eventium_client_t *client,
                              const eventium_request_t *request,
                              eventium_json_t **out, eventium_error_t **error)
{
    if (!client || !request) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_send requires a client and a request");
    }
    if (out) {
        *out = NULL;
    }
    ev_response response;
    ev_response_init(&response);
    eventium_status status = ev_send_internal(client, request, "application/json",
                                              &response, error);
    if (status != EVENTIUM_OK) {
        ev_response_reset(&response);
        return status;
    }
    if (out && response.body.len > 0) {
        eventium_json_t *value = NULL;
        eventium_error_t *parse_error = NULL;
        if (eventium_json_parse(response.body.data, response.body.len, &value,
                                &parse_error) != EVENTIUM_OK) {
            ev_response_reset(&response);
            return ev_fail(error, parse_error);
        }
        *out = value;
    }
    ev_response_reset(&response);
    return EVENTIUM_OK;
}

eventium_status eventium_send_raw(eventium_client_t *client,
                                  const eventium_request_t *request, char **out,
                                  size_t *out_length, eventium_error_t **error)
{
    if (!client || !request || !out) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_send_raw requires a client, a request and an out "
                        "pointer");
    }
    *out = NULL;
    if (out_length) {
        *out_length = 0;
    }
    ev_response response;
    ev_response_init(&response);
    eventium_status status = ev_send_internal(client, request, "application/json",
                                              &response, error);
    if (status != EVENTIUM_OK) {
        ev_response_reset(&response);
        return status;
    }
    if (out_length) {
        *out_length = response.body.len;
    }
    *out = ev_buf_release(&response.body);
    ev_response_reset(&response);
    return *out ? EVENTIUM_OK
                : ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                           "out of memory returning a response body");
}
