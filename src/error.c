/*
 * Error objects, and the mapping from a non-2xx response onto one.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The gateway speaks THREE error dialects, and a client that understands only
 * one reports the other two as "unknown error":
 *
 *   1. eventium.error.v1 -- the canonical envelope, the only one the published
 *      contract describes.
 *   2. A flat {"error": "Invalid API key"} from the credential layer, emitted
 *      BEFORE a handler runs. Observed live for every 401.
 *   3. The framework's own {"code": 405, "message": ...} for an unrouted path.
 */

#include "internal.h"

#include <stdarg.h>

/* ---------------------------------------------------------- construction */

static eventium_error_t *ev_error_alloc(void)
{
    eventium_error_t *error = (eventium_error_t *)calloc(1, sizeof(*error));
    if (error) {
        error->retry_after_seconds = -1.0;
    }
    return error;
}

static char *ev_vformat(const char *fmt, va_list args)
{
    va_list probe;
    va_copy(probe, args);
    int needed = vsnprintf(NULL, 0, fmt, probe);
    va_end(probe);
    if (needed < 0) {
        return NULL;
    }
    char *text = (char *)malloc((size_t)needed + 1);
    if (!text) {
        return NULL;
    }
    (void)vsnprintf(text, (size_t)needed + 1, fmt, args);
    return text;
}

eventium_error_t *ev_error_new(eventium_status status, const char *code,
                               const char *fmt, ...)
{
    eventium_error_t *error = ev_error_alloc();
    if (!error) {
        return NULL;
    }
    error->status = status;
    error->code = ev_strdup(code ? code : "");
    va_list args;
    va_start(args, fmt);
    error->message = ev_vformat(fmt, args);
    va_end(args);
    if (!error->code || !error->message) {
        eventium_error_free(error);
        return NULL;
    }
    return error;
}

eventium_status ev_fail(eventium_error_t **slot, eventium_error_t *error)
{
    eventium_status status = error ? error->status : EVENTIUM_ERR_OUT_OF_MEMORY;
    if (slot) {
        *slot = error;
    } else {
        /* A caller who passed NULL does not want the detail, but the object
         * still has to be released rather than leaked. */
        eventium_error_free(error);
    }
    return status;
}

eventium_status ev_failf(eventium_error_t **slot, eventium_status status,
                         const char *code, const char *fmt, ...)
{
    eventium_error_t *error = ev_error_alloc();
    if (!error) {
        if (slot) {
            *slot = NULL;
        }
        return EVENTIUM_ERR_OUT_OF_MEMORY;
    }
    error->status = status;
    error->code = ev_strdup(code ? code : "");
    va_list args;
    va_start(args, fmt);
    error->message = ev_vformat(fmt, args);
    va_end(args);
    if (!error->code || !error->message) {
        eventium_error_free(error);
        if (slot) {
            *slot = NULL;
        }
        return EVENTIUM_ERR_OUT_OF_MEMORY;
    }
    return ev_fail(slot, error);
}

void eventium_error_free(eventium_error_t *error)
{
    if (!error) {
        return;
    }
    free(error->code);
    free(error->message);
    free(error->request_id);
    free(error->capability);
    eventium_json_free(error->details);
    free(error);
}

/* ------------------------------------------------------------- accessors */

eventium_status eventium_error_status(const eventium_error_t *error)
{
    return error ? error->status : EVENTIUM_OK;
}

int eventium_error_http_status(const eventium_error_t *error)
{
    return error ? error->http_status : 0;
}

const char *eventium_error_code(const eventium_error_t *error)
{
    return (error && error->code) ? error->code : "";
}

const char *eventium_error_message(const eventium_error_t *error)
{
    return (error && error->message) ? error->message : "";
}

const char *eventium_error_request_id(const eventium_error_t *error)
{
    return (error && error->request_id) ? error->request_id : "";
}

const char *eventium_error_capability(const eventium_error_t *error)
{
    return (error && error->capability) ? error->capability : "";
}

bool eventium_error_retryable(const eventium_error_t *error)
{
    return error ? error->retryable : false;
}

bool eventium_error_retryable_stated(const eventium_error_t *error)
{
    return error ? error->retryable_stated : false;
}

const eventium_json_t *eventium_error_details(const eventium_error_t *error)
{
    return error ? error->details : NULL;
}

double eventium_error_retry_after_seconds(const eventium_error_t *error)
{
    return error ? error->retry_after_seconds : -1.0;
}

/* --------------------------------------------------------- retry parsing */

/**
 * Parse Retry-After; delta-seconds only.
 *
 * The HTTP-date form is deliberately not honoured: acting on an absolute
 * timestamp means trusting the client clock, and a skewed clock turns a
 * polite wait into either a hot loop or a hang.
 */
static double ev_parse_retry_after(const char *raw)
{
    if (!raw) {
        return -1.0;
    }
    char *copy = ev_strdup(raw);
    if (!copy) {
        return -1.0;
    }
    ev_trim(copy);
    char *end = NULL;
    double seconds = strtod(copy, &end);
    bool clean = end && *end == '\0' && end != copy;
    free(copy);
    if (!clean || seconds < 0.0) {
        return -1.0;
    }
    return seconds;
}

/** Statuses treated as transient when the server says nothing either way. */
static bool ev_status_is_transient(int http_status)
{
    switch (http_status) {
    case 408: case 425: case 429: case 500: case 502: case 503: case 504:
        return true;
    default:
        return false;
    }
}

/* ------------------------------------------------- the three dialects */

eventium_error_t *ev_error_from_response(int http_status, const char *body,
                                         size_t body_len,
                                         const char *request_id_header,
                                         const char *retry_after_header,
                                         const char *location_header)
{
    eventium_error_t *error = ev_error_alloc();
    if (!error) {
        return NULL;
    }
    error->status = (http_status >= 300 && http_status < 400)
                        ? EVENTIUM_ERR_HTTP
                        : EVENTIUM_ERR_HTTP;
    error->http_status = http_status;
    error->retryable = ev_status_is_transient(http_status);
    error->retryable_stated = false;
    error->retry_after_seconds = ev_parse_retry_after(retry_after_header);
    error->request_id = ev_strdup(request_id_header ? request_id_header : "");

    char *code = NULL;
    char *message = NULL;

    eventium_json_t *parsed = NULL;
    if (body && body_len > 0) {
        /* A non-JSON body is not an error here: the raw text becomes the
         * message below, which is more useful than "could not parse". */
        (void)eventium_json_parse(body, body_len, &parsed, NULL);
    }

    if (parsed && parsed->type == EVENTIUM_JSON_OBJECT) {
        const eventium_json_t *envelope = eventium_json_get(parsed, "error");
        if (envelope && envelope->type == EVENTIUM_JSON_OBJECT) {
            /* Dialect 1: the canonical envelope. */
            code = ev_strdup(eventium_json_string(
                eventium_json_get(envelope, "code"), ""));
            message = ev_strdup(eventium_json_string(
                eventium_json_get(envelope, "message"), ""));
            const eventium_json_t *stated = eventium_json_get(envelope, "retryable");
            if (stated && stated->type == EVENTIUM_JSON_BOOL) {
                error->retryable = stated->as.boolean;
                error->retryable_stated = true;
            }
            const char *rid = eventium_json_string(
                eventium_json_get(envelope, "request_id"), NULL);
            if (rid && *rid) {
                free(error->request_id);
                error->request_id = ev_strdup(rid);
            }
            const char *capability = eventium_json_string(
                eventium_json_get(envelope, "capability"), NULL);
            if (capability) {
                error->capability = ev_strdup(capability);
            }
            const eventium_json_t *details = eventium_json_get(envelope, "details");
            if (details) {
                /* Copied by round-trip so the error owns it and the parsed
                 * document can be freed below. */
                char *text = NULL;
                if (eventium_json_write(details, &text, NULL) == EVENTIUM_OK && text) {
                    (void)eventium_json_parse(text, SIZE_MAX, &error->details, NULL);
                    free(text);
                }
            }
        } else if (envelope && envelope->type == EVENTIUM_JSON_STRING) {
            /* Dialect 2: the credential layer, before any handler runs. */
            message = ev_strdup(envelope->as.string);
        }
        if (!message || !*message) {
            static const char *const fallbacks[] = {"message", "detail",
                                                    "error_description", NULL};
            for (size_t i = 0; fallbacks[i]; i++) {
                const char *text = eventium_json_string(
                    eventium_json_get(parsed, fallbacks[i]), NULL);
                if (text && *text) {
                    free(message);
                    message = ev_strdup(text);
                    break;
                }
            }
        }
        if (!code || !*code) {
            /*
             * Dialect 3: the framework puts the numeric status in "code".
             * That is the status, not a machine-readable code, so only a
             * STRING is accepted here -- otherwise "405" would masquerade as
             * a code the server chose.
             */
            const char *text = eventium_json_string(eventium_json_get(parsed, "code"), NULL);
            if (text && *text) {
                free(code);
                code = ev_strdup(text);
            }
        }
    }

    if ((!message || !*message) && http_status >= 300 && http_status < 400) {
        free(message);
        ev_buf buf;
        ev_buf_init(&buf);
        (void)ev_buf_printf(&buf,
                            "the gateway answered %d and this client does not follow "
                            "that redirect; Location was \"%s\"",
                            http_status, location_header ? location_header : "(none)");
        message = ev_buf_release(&buf);
        if (!code || !*code) {
            free(code);
            code = ev_strdup("UNEXPECTED_REDIRECT");
        }
    }

    if (!message || !*message) {
        free(message);
        if (body && body_len > 0) {
            size_t copy_len = body_len < 500 ? body_len : 500;
            message = ev_strndup(body, copy_len);
            if (message) {
                ev_trim(message);
            }
        }
        if (!message || !*message) {
            free(message);
            ev_buf buf;
            ev_buf_init(&buf);
            (void)ev_buf_printf(&buf, "HTTP %d", http_status);
            message = ev_buf_release(&buf);
        }
    }

    if (!code || !*code) {
        /* Clearly synthetic, so it is never mistaken for a server code. */
        free(code);
        ev_buf buf;
        ev_buf_init(&buf);
        (void)ev_buf_printf(&buf, "HTTP_%d", http_status);
        code = ev_buf_release(&buf);
    }

    eventium_json_free(parsed);
    error->code = code;
    error->message = message;
    if (!error->code || !error->message || !error->request_id) {
        eventium_error_free(error);
        return NULL;
    }
    return error;
}

/* ------------------------------------------------------- retry decisions */

bool ev_should_retry_status(const eventium_error_t *error, const char *method,
                            const char *idempotency_key)
{
    if (!error) {
        return false;
    }
    if (!ev_status_is_transient(error->http_status) && !error->retryable_stated) {
        return false;
    }
    if (!error->retryable) {
        return false;
    }
    /*
     * Three independent grounds, any one of which is enough: the method is
     * safe, so a replay cannot create a second effect; the server stated
     * retryable, being the only party that knows whether its handler had an
     * effect before failing; or the caller supplied an idempotency key.
     *
     * Absent all three, a 503 on a POST is NOT retried: the request may well
     * have been applied, and a silent duplicate is worse than a visible
     * error.
     *
     * "THE CALLER SUPPLIED" IS LOAD-BEARING, and became more so on
     * 2026-12-11. Since that date this SDK sends an `Idempotency-Key` on
     * EVERY unsafe request, minting one when the caller has none, because the
     * gateway requires the header -- `IdempotencyService.claim` defaults to
     * `required=True` at some fifty call sites, against five operations the
     * published contract names. So "a key is present" is now true of almost
     * every write and can no longer mean anything here.
     *
     * The minted key deliberately never reaches this function. It makes the
     * request CONFORM; it does not make a replay SAFE, because on the paths
     * the contract does not name there is no evidence the gateway holds a
     * claim to deduplicate against, and a retry there would be a real
     * duplicate write. A caller who passes their own key is asserting they
     * want that replay, and that is a different statement.
     *
     * The observable retry behaviour of this SDK was unchanged by the header
     * work. If this parameter is ever fed the effective key instead of the
     * request's own, that stops being true silently -- which is why
     * ev_build_headers takes the effective key as a separate argument.
     */
    if (ev_method_is_safe(method)) {
        return true;
    }
    if (error->retryable_stated) {
        return true;
    }
    return idempotency_key && *idempotency_key;
}

bool ev_method_is_safe(const char *method)
{
    return ev_str_eq_ci(method, "GET") || ev_str_eq_ci(method, "HEAD") ||
           ev_str_eq_ci(method, "OPTIONS");
}

bool ev_should_retry_connection(const char *method, const char *idempotency_key)
{
    /* A transport failure does not say whether the server received and acted
     * on the request, so the same rule applies minus the server's own
     * statement, which by definition never arrived. */
    if (ev_method_is_safe(method)) {
        return true;
    }
    return idempotency_key && *idempotency_key;
}
