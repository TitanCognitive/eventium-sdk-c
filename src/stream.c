/*
 * NDJSON streaming.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * POST /api/chat/stream answers application/x-ndjson: one
 * eventium.chat.event.v1 object per line, in sequence order, ending with a
 * `done` event. It is NOT Server-Sent Events, so there is no `data:` prefix
 * and no SSE framing.
 *
 * The design question for C is who drives the loop. libcurl's easy interface
 * pushes bytes into a write callback, which would force either a callback API
 * on the caller or a thread with a queue. The multi interface lets us pull,
 * so eventium_stream_next can be an ordinary blocking call that returns one
 * event -- which is what a C caller expects, and what makes an early `break`
 * a cancellation rather than a leak.
 */

#include "internal.h"

#include <curl/curl.h>

/* How long one poll blocks. It bounds how late a cancellation from another
 * thread is noticed, so it is short enough to feel immediate and long enough
 * not to spin. */
#define EV_STREAM_POLL_MS 200

struct eventium_stream {
    CURLM *multi;
    CURL *easy;
    struct curl_slist *headers;
    char *body;                 /* owned; libcurl borrows it for the upload */

    ev_buf pending;             /* bytes received but not yet a whole line */
    size_t consumed;            /* how much of `pending` has been handed out */
    eventium_json_t *current;   /* the event most recently returned */

    char *last_event_id;
    char *request_id;
    int64_t last_sequence;
    bool have_sequence;
    bool saw_terminal;
    bool finished;              /* libcurl reports the transfer complete */
    bool cancelled;

    long http_status;
    char *header_request_id;
    char *header_retry_after;
    char *header_location;

    const eventium_config_t *config;
};

/* ------------------------------------------------------------- callbacks */

/**
 * Discard the bytes already handed to the caller.
 *
 * Without this the buffer grows for the whole turn and the cap below starts
 * measuring the response rather than a line -- so a long but perfectly
 * well-formed chat turn would abort at 8MB.
 *
 * Safe without a lock: the write callback only runs inside
 * curl_multi_perform, which only the reading thread calls.
 */
static void ev_stream_compact(eventium_stream_t *stream)
{
    if (stream->consumed == 0 || !stream->pending.data) {
        return;
    }
    size_t remaining = stream->pending.len - stream->consumed;
    if (remaining > 0) {
        memmove(stream->pending.data, stream->pending.data + stream->consumed,
                remaining);
    }
    stream->pending.len = remaining;
    stream->pending.data[remaining] = '\0';
    stream->consumed = 0;
}

static size_t ev_stream_write(char *data, size_t size, size_t count, void *user_data)
{
    eventium_stream_t *stream = (eventium_stream_t *)user_data;
    size_t total = size * count;
    ev_stream_compact(stream);
    if (stream->pending.len + total > EV_MAX_LINE_BYTES) {
        /* A single line larger than this is not an event, it is a runaway
         * upstream; aborting beats growing the buffer without limit. */
        return 0;
    }
    return ev_buf_append(&stream->pending, data, total) == 0 ? total : 0;
}

static size_t ev_stream_header(char *data, size_t size, size_t count, void *user_data)
{
    eventium_stream_t *stream = (eventium_stream_t *)user_data;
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
            slot = &stream->header_request_id;
        } else if (ev_str_eq_ci(name, "retry-after")) {
            slot = &stream->header_retry_after;
        } else if (ev_str_eq_ci(name, "location")) {
            slot = &stream->header_location;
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

/* ------------------------------------------------------------- lifecycle */

static void ev_stream_destroy(eventium_stream_t *stream)
{
    if (!stream) {
        return;
    }
    if (stream->multi && stream->easy) {
        curl_multi_remove_handle(stream->multi, stream->easy);
    }
    if (stream->easy) {
        curl_easy_cleanup(stream->easy);
    }
    if (stream->multi) {
        curl_multi_cleanup(stream->multi);
    }
    curl_slist_free_all(stream->headers);
    free(stream->body);
    ev_buf_reset(&stream->pending);
    eventium_json_free(stream->current);
    free(stream->last_event_id);
    free(stream->request_id);
    free(stream->header_request_id);
    free(stream->header_retry_after);
    free(stream->header_location);
    free(stream);
}

void eventium_stream_free(eventium_stream_t *stream)
{
    /* Freeing closes the connection, which is how a caller cancels a turn
     * after an early break. */
    ev_stream_destroy(stream);
}

/** Pump the multi handle once; returns -1 on a transport failure. */
static int ev_stream_pump(eventium_stream_t *stream)
{
    int running = 0;
    CURLMcode mc = curl_multi_perform(stream->multi, &running);
    if (mc != CURLM_OK) {
        return -1;
    }
    if (running == 0) {
        stream->finished = true;
        return 0;
    }
    /* Block until there is something to do, with a bounded wait so a
     * cancellation from another thread is noticed promptly. */
    int numfds = 0;
#if LIBCURL_VERSION_NUM >= 0x074200   /* 7.66.0 */
    mc = curl_multi_poll(stream->multi, NULL, 0, EV_STREAM_POLL_MS, &numfds);
#else
    mc = curl_multi_wait(stream->multi, NULL, 0, EV_STREAM_POLL_MS, &numfds);
    if (mc == CURLM_OK && numfds == 0) {
        /* Before curl_multi_poll existed, curl_multi_wait returned at once
         * when it had no descriptor to watch, which turns this into a spin. */
        ev_sleep_ms(20);
    }
#endif
    return (mc == CURLM_OK) ? 0 : -1;
}

eventium_status ev_stream_open_internal(eventium_client_t *client, const char *path,
                                        const char *json_body,
                                        const char *last_event_id,
                                        const char *idempotency_key,
                                        eventium_stream_t **out,
                                        eventium_error_t **error)
{
    if (!client || !path || !out) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_stream_open requires a client, a path and an out "
                        "pointer");
    }
    *out = NULL;

    eventium_stream_t *stream = (eventium_stream_t *)calloc(1, sizeof(*stream));
    if (!stream) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory allocating a stream");
    }
    ev_buf_init(&stream->pending);
    stream->config = client->config;
    stream->last_sequence = 0;

    eventium_request_t *request = NULL;
    eventium_status status = eventium_request_new("POST", path, &request, error);
    if (status != EVENTIUM_OK) {
        ev_stream_destroy(stream);
        return status;
    }
    if (json_body) {
        status = eventium_request_set_json_body(request, json_body, error);
    }
    if (status == EVENTIUM_OK && last_event_id && *last_event_id) {
        status = eventium_request_add_header(request, "Last-Event-ID", last_event_id,
                                             error);
    }
    if (status == EVENTIUM_OK && idempotency_key && *idempotency_key) {
        status = eventium_request_set_idempotency_key(request, idempotency_key,
                                                      error);
    }
    if (status != EVENTIUM_OK) {
        eventium_request_free(request);
        ev_stream_destroy(stream);
        return status;
    }

    char *url = ev_build_url(client->config->base_url, request);
    bool out_of_memory = false;
    /*
     * A stream opens with POST, so it needs an Idempotency-Key exactly as any
     * other write does -- POST /api/chat/stream is one of the five operations
     * the contract names, and it answered 422 VALIDATION_FAILED without the
     * header before 0.1.6.
     *
     * Minted here rather than inside ev_build_headers because this path has
     * its own lifetime: a stream is opened once and never retried by this
     * SDK, so there is no attempt loop to be stable across, but the key must
     * still outlive the header list being built from it.
     *
     * A caller who wants the gateway to deduplicate a reconnect sets the key
     * on the request; theirs wins. Note that re-attaching to a RUNNING turn is
     * a different mechanism -- that is client_request_id in the body, and
     * re-sending the same one is what makes a reconnect resume rather than
     * dispatch a second execution.
     */
    /* As in client.c: a caller who set the header through
     * eventium_request_add_header would otherwise receive it twice, and the
     * gateway reads the first. Streams build their own request here, so only
     * ev_stream_open_internal's own caller can have set one. */
    bool header_already_set = false;
    for (size_t i = 0; i < request->header_count; i++) {
        if (ev_str_eq_ci(request->headers[i].name, "Idempotency-Key")) {
            header_already_set = true;
            break;
        }
    }
    char *minted_key = NULL;
    const char *effective_key = request->idempotency_key;
    if (!(effective_key && *effective_key) && !header_already_set) {
        minted_key = ev_uuid4();
        effective_key = minted_key; /* NULL where no CSPRNG exists; see client.c */
    }
    stream->headers = ev_build_headers(client, request, "application/x-ndjson",
                                       effective_key, &out_of_memory);
    free(minted_key);
    stream->body = json_body ? ev_strdup(json_body) : NULL;
    stream->multi = curl_multi_init();
    stream->easy = curl_easy_init();
    eventium_request_free(request);

    if (!url || out_of_memory || !stream->multi || !stream->easy ||
        (json_body && !stream->body)) {
        free(url);
        ev_stream_destroy(stream);
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory opening a stream");
    }

    curl_easy_setopt(stream->easy, CURLOPT_URL, url);
    curl_easy_setopt(stream->easy, CURLOPT_CUSTOMREQUEST, "POST");
    curl_easy_setopt(stream->easy, CURLOPT_HTTPHEADER, stream->headers);
    curl_easy_setopt(stream->easy, CURLOPT_WRITEFUNCTION, ev_stream_write);
    curl_easy_setopt(stream->easy, CURLOPT_WRITEDATA, stream);
    curl_easy_setopt(stream->easy, CURLOPT_HEADERFUNCTION, ev_stream_header);
    curl_easy_setopt(stream->easy, CURLOPT_HEADERDATA, stream);
    curl_easy_setopt(stream->easy, CURLOPT_CONNECTTIMEOUT_MS,
                     (long)client->config->connect_timeout_ms);
    /* The stream budget, not the request budget: a chat turn can legitimately
     * run for minutes. */
    curl_easy_setopt(stream->easy, CURLOPT_TIMEOUT_MS,
                     (long)client->config->stream_timeout_ms);
    curl_easy_setopt(stream->easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(stream->easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(stream->easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(stream->easy, CURLOPT_SSL_VERIFYHOST, 2L);
    if (stream->body) {
        curl_easy_setopt(stream->easy, CURLOPT_POSTFIELDS, stream->body);
        curl_easy_setopt(stream->easy, CURLOPT_POSTFIELDSIZE_LARGE,
                         (curl_off_t)strlen(stream->body));
    }
    free(url);

    if (curl_multi_add_handle(stream->multi, stream->easy) != CURLM_OK) {
        ev_stream_destroy(stream);
        return ev_failf(error, EVENTIUM_ERR_CONNECTION, "STREAM_START_FAILED",
                        "could not start the stream transfer");
    }

    /*
     * Pump until the status line and headers have arrived, so an
     * authentication or entitlement failure is an error HERE rather than an
     * empty stream the caller has to interpret.
     */
    while (!stream->finished && stream->http_status == 0) {
        if (ev_stream_pump(stream) != 0) {
            ev_stream_destroy(stream);
            return ev_failf(error, EVENTIUM_ERR_CONNECTION, "STREAM_FAILED",
                            "the stream failed while opening");
        }
        curl_easy_getinfo(stream->easy, CURLINFO_RESPONSE_CODE, &stream->http_status);
        if (stream->pending.len > 0) {
            break;      /* a body byte arrived, so the status is settled */
        }
    }
    curl_easy_getinfo(stream->easy, CURLINFO_RESPONSE_CODE, &stream->http_status);

    if (stream->http_status >= 300) {
        /* Drain so the error body is complete before reporting it. */
        while (!stream->finished) {
            if (ev_stream_pump(stream) != 0) {
                break;
            }
        }
        eventium_error_t *http_error = ev_error_from_response(
            (int)stream->http_status, stream->pending.data, stream->pending.len,
            stream->header_request_id, stream->header_retry_after,
            stream->header_location);
        ev_stream_destroy(stream);
        return http_error ? ev_fail(error, http_error)
                          : ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                                     "out of memory building a stream error");
    }
    if (stream->http_status == 0) {
        ev_stream_destroy(stream);
        return ev_failf(error, EVENTIUM_ERR_CONNECTION, "STREAM_NO_RESPONSE",
                        "the stream produced no HTTP response");
    }

    if (stream->header_request_id) {
        stream->request_id = ev_strdup(stream->header_request_id);
    }
    ev_log(stream->config, EVENTIUM_LOG_DEBUG, "stream open %s -> %ld request_id=%s",
           path, stream->http_status,
           stream->request_id ? stream->request_id : "(none)");
    *out = stream;
    return EVENTIUM_OK;
}

eventium_status eventium_stream_open(eventium_client_t *client, const char *path,
                                     const char *json_body, const char *last_event_id,
                                     eventium_stream_t **out, eventium_error_t **error)
{
    /* The public entry point takes no key; one is minted for this POST like
     * any other write. A caller who needs their own uses the chat helper. */
    return ev_stream_open_internal(client, path, json_body, last_event_id, NULL,
                                   out, error);
}

/* ------------------------------------------------------------- iteration */

/** Record one event and raise anything that makes it a failure. */
static eventium_status ev_stream_observe(eventium_stream_t *stream,
                                         const eventium_json_t *event,
                                         eventium_error_t **error)
{
    const char *event_id = eventium_json_string(eventium_json_get(event, "event_id"), NULL);
    if (event_id && *event_id) {
        free(stream->last_event_id);
        stream->last_event_id = ev_strdup(event_id);
    }
    const char *request_id = eventium_json_string(
        eventium_json_get(event, "request_id"), NULL);
    if (request_id && *request_id && !stream->request_id) {
        stream->request_id = ev_strdup(request_id);
    }
    const eventium_json_t *sequence = eventium_json_get(event, "sequence");
    if (sequence && eventium_json_type_of(sequence) == EVENTIUM_JSON_NUMBER) {
        int64_t value = eventium_json_int(sequence, 0);
        if (stream->have_sequence && value <= stream->last_sequence) {
            return ev_failf(error, EVENTIUM_ERR_STREAM, "STREAM_OUT_OF_ORDER",
                            "chat stream events arrived out of order: sequence %lld "
                            "followed %lld",
                            (long long)value, (long long)stream->last_sequence);
        }
        stream->last_sequence = value;
        stream->have_sequence = true;
    }
    if (eventium_event_is_terminal(event)) {
        stream->saw_terminal = true;
    }
    const char *type = eventium_event_type(event);
    if (strcmp(type, "error") == 0) {
        const eventium_json_t *data = eventium_json_get(event, "data");
        const char *code = eventium_json_string(eventium_json_get(data, "code"),
                                                "STREAM_ERROR");
        const char *message = eventium_json_string(eventium_json_get(data, "message"),
                                                   "chat stream reported an error");
        eventium_error_t *failure = ev_error_new(EVENTIUM_ERR_STREAM, code, "%s", message);
        if (failure) {
            failure->retryable = eventium_json_bool(
                eventium_json_get(data, "retryable"), false);
            failure->retryable_stated = true;
            free(failure->request_id);
            failure->request_id = ev_strdup(stream->request_id ? stream->request_id : "");
        }
        return failure ? ev_fail(error, failure)
                       : ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                                  "out of memory building a stream error");
    }
    return EVENTIUM_OK;
}

/** Take the next complete line out of the pending buffer, or NULL. */
static char *ev_stream_take_line(eventium_stream_t *stream, bool flush)
{
    const char *base = stream->pending.data;
    if (!base) {
        return NULL;
    }
    size_t available = stream->pending.len - stream->consumed;
    if (available == 0) {
        return NULL;
    }
    const char *start = base + stream->consumed;
    const char *newline = (const char *)memchr(start, '\n', available);
    if (!newline) {
        if (!flush) {
            return NULL;
        }
        /* End of stream with no trailing newline: the remainder is a line. */
        char *line = ev_strndup(start, available);
        stream->consumed = stream->pending.len;
        return line;
    }
    size_t length = (size_t)(newline - start);
    char *line = ev_strndup(start, length);
    stream->consumed += length + 1;
    return line;
}

eventium_status eventium_stream_next(eventium_stream_t *stream,
                                     const eventium_json_t **out,
                                     eventium_error_t **error)
{
    if (!stream || !out) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_stream_next requires a stream and an out pointer");
    }
    *out = NULL;

    for (;;) {
        if (stream->cancelled) {
            return ev_failf(error, EVENTIUM_ERR_CANCELLED, "CANCELLED",
                            "the chat stream was cancelled");
        }
        char *line = ev_stream_take_line(stream, stream->finished);
        if (line) {
            ev_trim(line);
            if (*line == '\0') {
                free(line);
                continue;       /* blank lines carry no event */
            }
            eventium_json_t *event = NULL;
            eventium_error_t *parse_error = NULL;
            if (eventium_json_parse(line, SIZE_MAX, &event, &parse_error) != EVENTIUM_OK) {
                free(line);
                return ev_fail(error, parse_error);
            }
            free(line);
            if (eventium_json_type_of(event) != EVENTIUM_JSON_OBJECT) {
                eventium_json_free(event);
                return ev_failf(error, EVENTIUM_ERR_RESPONSE, "INVALID_EVENT",
                                "a chat stream line was not a JSON object");
            }
            /* Replace the previously returned event: the header documents
             * that a returned event is borrowed only until the next call. */
            eventium_json_free(stream->current);
            stream->current = event;
            eventium_status status = ev_stream_observe(stream, event, error);
            if (status != EVENTIUM_OK) {
                return status;
            }
            *out = event;
            return EVENTIUM_OK;
        }

        if (stream->finished) {
            if (!stream->saw_terminal) {
                /*
                 * The HTTP status was 200. Without a terminal event the turn
                 * is incomplete, and silence here is how a caller ships half
                 * an answer believing it is whole.
                 */
                return ev_failf(error, EVENTIUM_ERR_STREAM, "STREAM_TRUNCATED",
                                "chat stream ended without a terminal event; the turn "
                                "may be incomplete. Resume with last_event_id=\"%s\"",
                                stream->last_event_id ? stream->last_event_id : "");
            }
            return EVENTIUM_OK;     /* *out stays NULL: end of stream */
        }

        if (ev_stream_pump(stream) != 0) {
            return ev_failf(error, EVENTIUM_ERR_CONNECTION, "STREAM_FAILED",
                            "the chat stream failed while reading");
        }
    }
}

void eventium_stream_cancel(eventium_stream_t *stream)
{
    if (stream) {
        /* A plain flag, read by the loop above. Safe from another thread for
         * the purpose it serves: the worst case is one extra poll interval
         * before the reader notices. */
        stream->cancelled = true;
    }
}

const char *eventium_stream_last_event_id(const eventium_stream_t *stream)
{
    return (stream && stream->last_event_id) ? stream->last_event_id : "";
}

const char *eventium_stream_request_id(const eventium_stream_t *stream)
{
    return (stream && stream->request_id) ? stream->request_id : "";
}

bool eventium_stream_completed(const eventium_stream_t *stream)
{
    return stream ? stream->saw_terminal : false;
}

/* ---------------------------------------------------------- event helpers */

const char *eventium_event_type(const eventium_json_t *event)
{
    return eventium_json_string(eventium_json_get(event, "type"), "");
}

bool eventium_event_is_terminal(const eventium_json_t *event)
{
    const char *type = eventium_event_type(event);
    return strcmp(type, "done") == 0 || strcmp(type, "error") == 0 ||
           strcmp(type, "request.cancelled") == 0;
}

const char *eventium_event_text(const eventium_json_t *event)
{
    if (strcmp(eventium_event_type(event), "response.delta") != 0) {
        return "";
    }
    const eventium_json_t *data = eventium_json_get(event, "data");
    static const char *const keys[] = {"delta", "text", "content", NULL};
    for (size_t i = 0; keys[i]; i++) {
        const char *value = eventium_json_string(eventium_json_get(data, keys[i]), NULL);
        if (value) {
            return value;
        }
    }
    return "";
}
