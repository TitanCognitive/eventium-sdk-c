/*
 * libeventium -- the official Eventium API client for C.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * ---------------------------------------------------------------------------
 * ABI AND OWNERSHIP RULES -- read these once, they are the whole contract
 * ---------------------------------------------------------------------------
 *
 * 1. EVERY TYPE IS OPAQUE. No struct layout appears in this header, so adding
 *    a field in a future release cannot change your struct sizes or offsets.
 *    You never allocate one of our types yourself.
 *
 * 2. EVERY `_new` HAS EXACTLY ONE `_free`. Ownership is stated per function
 *    below rather than in a README, because the call site is where you need
 *    it. The rules, in short:
 *
 *      - You own what a function returns through an `out` pointer, and you
 *        free it with the matching `_free`.
 *      - A `const char *` returned by an accessor is BORROWED: it lives as
 *        long as the object you read it from, and you must not free it.
 *      - Passing NULL to any `_free` is a no-op, so cleanup paths do not need
 *        a NULL check.
 *      - Freeing a parent does NOT free values you already took ownership of,
 *        and does NOT invalidate copies you made.
 *
 * 3. ERRORS ARE OUT-PARAMETERS, NEVER AN ERRNO. The gateway's failures carry
 *    a machine-readable code, a message, a request id and a retryable flag;
 *    an `int` cannot express that. Every fallible call takes
 *    `eventium_error_t **error` as its last parameter. On success it is left
 *    untouched and the function returns EVENTIUM_OK. On failure it is set to
 *    an object you own and must free. Passing NULL for `error` is allowed and
 *    discards the detail.
 *
 * 4. THREAD SAFETY. An `eventium_client_t` is safe to use from multiple
 *    threads concurrently; it serialises access to its connection pool. An
 *    `eventium_stream_t`, `eventium_json_t` and `eventium_error_t` are NOT --
 *    each belongs to one thread at a time. `eventium_global_init` must be
 *    called once before the first client, from a single thread.
 *
 * 5. NO GLOBAL STATE BEYOND THAT. The library keeps no ambient configuration
 *    and reads no environment variable unless you ask it to, via
 *    `eventium_config_from_env`.
 *
 * Minimum standard: C11. Platforms: Linux, macOS, Windows.
 */

#ifndef EVENTIUM_H
#define EVENTIUM_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32) && defined(EVENTIUM_SHARED)
#  if defined(EVENTIUM_BUILDING)
#    define EVENTIUM_API __declspec(dllexport)
#  else
#    define EVENTIUM_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) && __GNUC__ >= 4
#  define EVENTIUM_API __attribute__((visibility("default")))
#else
#  define EVENTIUM_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ===================================================================== */
/* Version                                                               */
/* ===================================================================== */

#define EVENTIUM_VERSION_MAJOR 0
#define EVENTIUM_VERSION_MINOR 1
#define EVENTIUM_VERSION_PATCH 7
#define EVENTIUM_VERSION_STRING "0.1.7"

/** The library version actually linked, which may differ from the headers. */
EVENTIUM_API const char *eventium_version(void);

/**
 * The `info.version` of the API contract this build implements, e.g.
 * "2026-12-10.1". Borrowed; never free it.
 */
EVENTIUM_API const char *eventium_contract_version(void);

/**
 * The pinned OpenAPI document, as JSON text. Borrowed, NUL-terminated, and
 * embedded in the library so no file or network access is needed.
 */
EVENTIUM_API const char *eventium_contract_json(void);

/* ===================================================================== */
/* Status codes                                                          */
/* ===================================================================== */

/**
 * The outcome class of a call.
 *
 * This is deliberately coarse: it tells you how to branch, while
 * `eventium_error_t` carries what happened. Checking `== EVENTIUM_OK` is the
 * only test most code needs.
 */
typedef enum eventium_status {
    EVENTIUM_OK = 0,

    /** A local misconfiguration. No request was sent. */
    EVENTIUM_ERR_CONFIG = 1,
    /** An argument was NULL, empty or malformed. No request was sent. */
    EVENTIUM_ERR_INVALID_ARGUMENT = 2,
    /** Allocation failed. */
    EVENTIUM_ERR_OUT_OF_MEMORY = 3,

    /** No HTTP response was produced. */
    EVENTIUM_ERR_CONNECTION = 10,
    /** A timeout elapsed. */
    EVENTIUM_ERR_TIMEOUT = 11,
    /** Cancelled through `eventium_stream_cancel` or a cancel callback. */
    EVENTIUM_ERR_CANCELLED = 12,

    /** A non-2xx response. Read `eventium_error_http_status` for which. */
    EVENTIUM_ERR_HTTP = 20,
    /** A 2xx body could not be parsed as the contract describes. */
    EVENTIUM_ERR_RESPONSE = 21,
    /** A stream failed after the status was already 200. */
    EVENTIUM_ERR_STREAM = 22
} eventium_status;

/** A short, stable, human-readable name for a status. Borrowed. */
EVENTIUM_API const char *eventium_status_name(eventium_status status);

/* ===================================================================== */
/* Errors                                                                */
/* ===================================================================== */

typedef struct eventium_error eventium_error_t;

/**
 * Release an error.
 *
 * NULL is a no-op, so `eventium_error_free(error);` is safe on any path.
 */
EVENTIUM_API void eventium_error_free(eventium_error_t *error);

/** The status class. */
EVENTIUM_API eventium_status eventium_error_status(const eventium_error_t *error);

/**
 * The HTTP status, or 0 when the failure never reached a response.
 */
EVENTIUM_API int eventium_error_http_status(const eventium_error_t *error);

/**
 * The machine-readable code. BRANCH ON THIS, never on the message: prose
 * changes between releases and is not part of any contract.
 *
 * Falls back to a synthetic "HTTP_<status>" when the response carried no
 * code -- clearly synthetic, so it is never mistaken for one the server chose.
 * Borrowed; valid until the error is freed. Never NULL.
 */
EVENTIUM_API const char *eventium_error_code(const eventium_error_t *error);

/** The human-readable message. Borrowed, never NULL. */
EVENTIUM_API const char *eventium_error_message(const eventium_error_t *error);

/**
 * The gateway's request id, or "" if none. This is what Eventium support
 * needs to find your call. Borrowed.
 */
EVENTIUM_API const char *eventium_error_request_id(const eventium_error_t *error);

/**
 * The capability a 403 named, or "".
 *
 * Present means the credential's scope does not cover the operation; absent
 * on a 403 usually means membership or a plan gate instead.
 */
EVENTIUM_API const char *eventium_error_capability(const eventium_error_t *error);

/**
 * Whether a replay is worth attempting.
 *
 * IMPORTANT: Eventium answers 503 for permanent fail-closed dependency gates
 * as well as for ordinary unavailability, so a 503 is NOT automatically
 * transient. Trust this flag only when `eventium_error_retryable_stated` is
 * true; otherwise it is this library's inference from the status code.
 */
EVENTIUM_API bool eventium_error_retryable(const eventium_error_t *error);

/** Whether the server stated retryability, or this library inferred it. */
EVENTIUM_API bool eventium_error_retryable_stated(const eventium_error_t *error);

/**
 * The `details` object from the error envelope, or NULL.
 *
 * BORROWED: owned by the error, invalid once it is freed. Do not free it.
 */
EVENTIUM_API const struct eventium_json *eventium_error_details(
    const eventium_error_t *error);

/**
 * The server's Retry-After in seconds, or a negative value if it sent none.
 *
 * Only delta-seconds are honoured. The HTTP-date form is deliberately
 * ignored: acting on an absolute timestamp means trusting the client clock,
 * and a skewed clock turns a polite wait into a hot loop or a hang.
 */
EVENTIUM_API double eventium_error_retry_after_seconds(const eventium_error_t *error);

/* ===================================================================== */
/* JSON values                                                           */
/* ===================================================================== */

/**
 * An immutable JSON value.
 *
 * Responses are returned as these rather than as 30 generated struct types:
 * the contract marks several responses open, so a closed struct would drop
 * fields, and a C ABI full of structs cannot gain a field without breaking.
 */
typedef struct eventium_json eventium_json_t;

typedef enum eventium_json_type {
    EVENTIUM_JSON_NULL = 0,
    EVENTIUM_JSON_BOOL = 1,
    EVENTIUM_JSON_NUMBER = 2,
    EVENTIUM_JSON_STRING = 3,
    EVENTIUM_JSON_ARRAY = 4,
    EVENTIUM_JSON_OBJECT = 5
} eventium_json_type;

/** Parse `text` (`length` bytes, or SIZE_MAX to use strlen). You own `*out`. */
EVENTIUM_API eventium_status eventium_json_parse(
    const char *text, size_t length, eventium_json_t **out, eventium_error_t **error);

/** Release a value you own. NULL is a no-op. */
EVENTIUM_API void eventium_json_free(eventium_json_t *value);

EVENTIUM_API eventium_json_type eventium_json_type_of(const eventium_json_t *value);

/**
 * Look up an object member. BORROWED -- valid while the parent lives, and must
 * not be freed. Returns NULL when absent or when the parent is not an object.
 */
EVENTIUM_API const eventium_json_t *eventium_json_get(
    const eventium_json_t *object, const char *key);

/**
 * Follow a dotted path, e.g. "error.details.required_scope". BORROWED.
 *
 * Provided because the alternative is four nested NULL checks at every call
 * site, which is where C clients actually crash.
 *
 * An all-digit segment indexes an array: "details.missing_scopes.0". The
 * node's type decides, so an object with a key named "0" still resolves by
 * name.
 */
EVENTIUM_API const eventium_json_t *eventium_json_path(
    const eventium_json_t *value, const char *dotted_path);

EVENTIUM_API size_t eventium_json_array_length(const eventium_json_t *array);

/** Element `index` of an array, BORROWED, or NULL if out of range. */
EVENTIUM_API const eventium_json_t *eventium_json_at(
    const eventium_json_t *array, size_t index);

EVENTIUM_API size_t eventium_json_object_size(const eventium_json_t *object);

/** Key `index` of an object, BORROWED and NUL-terminated, or NULL. */
EVENTIUM_API const char *eventium_json_key_at(const eventium_json_t *object, size_t index);

/** Value `index` of an object, BORROWED, or NULL. */
EVENTIUM_API const eventium_json_t *eventium_json_value_at(
    const eventium_json_t *object, size_t index);

/**
 * The string value, or `fallback` when this is not a string.
 *
 * BORROWED. The fallback form means a caller never has to NULL-check before
 * `strcmp`, which is the usual source of a segfault in C bindings.
 */
EVENTIUM_API const char *eventium_json_string(
    const eventium_json_t *value, const char *fallback);

EVENTIUM_API double eventium_json_number(const eventium_json_t *value, double fallback);
EVENTIUM_API int64_t eventium_json_int(const eventium_json_t *value, int64_t fallback);
EVENTIUM_API bool eventium_json_bool(const eventium_json_t *value, bool fallback);

/**
 * The collection out of a "page" response, BORROWED, or NULL.
 *
 * The contract describes these as pages without naming the collection key for
 * every one, and the deployed gateway is not uniform ("threads" here, "items"
 * there). This tries each known key, which is honest about that; picking one
 * and getting it wrong would report an empty page from a non-empty response.
 */
EVENTIUM_API const eventium_json_t *eventium_json_page_items(const eventium_json_t *page);

/**
 * Serialise to NUL-terminated JSON text. You own `*out`; free it with
 * `eventium_string_free`.
 */
EVENTIUM_API eventium_status eventium_json_write(
    const eventium_json_t *value, char **out, eventium_error_t **error);

/** Free a string this library gave you ownership of. NULL is a no-op. */
EVENTIUM_API void eventium_string_free(char *text);

/* ===================================================================== */
/* Configuration                                                         */
/* ===================================================================== */

typedef struct eventium_config eventium_config_t;

/** A configuration with the documented defaults. You own `*out`. */
EVENTIUM_API eventium_status eventium_config_new(
    eventium_config_t **out, eventium_error_t **error);

/** Release a configuration. NULL is a no-op. Safe after a client is built. */
EVENTIUM_API void eventium_config_free(eventium_config_t *config);

/**
 * Fill from the environment: EVENTIUM_API_KEY, EVENTIUM_BEARER_TOKEN,
 * EVENTIUM_BASE_URL. Explicit setters called afterwards win.
 */
EVENTIUM_API eventium_status eventium_config_from_env(
    eventium_config_t *config, eventium_error_t **error);

/**
 * Gateway base URL. Defaults to https://api.eventium.ai.
 *
 * Refuses a plaintext http:// URL while a credential is set, unless the host
 * is localhost -- sending a credential without TLS is a configuration error,
 * not a warning.
 */
EVENTIUM_API eventium_status eventium_config_set_base_url(
    eventium_config_t *config, const char *base_url, eventium_error_t **error);

/**
 * The API key, sent as `X-Api-Key`. Copied immediately; the caller's buffer
 * may be freed or zeroed afterwards.
 *
 * Setting an API key clears any bearer token and vice versa: the gateway
 * accepts one credential per request, and sending two makes which one
 * authorised the call unanswerable from the client side.
 */
EVENTIUM_API eventium_status eventium_config_set_api_key(
    eventium_config_t *config, const char *api_key, eventium_error_t **error);

/** A user bearer token, sent as `Authorization: Bearer`. Copied. */
EVENTIUM_API eventium_status eventium_config_set_bearer_token(
    eventium_config_t *config, const char *token, eventium_error_t **error);

/** Connect timeout. Default 10 s. Zero means the library default. */
EVENTIUM_API eventium_status eventium_config_set_connect_timeout_ms(
    eventium_config_t *config, long milliseconds, eventium_error_t **error);

/** Whole-request timeout. Default 60 s. */
EVENTIUM_API eventium_status eventium_config_set_request_timeout_ms(
    eventium_config_t *config, long milliseconds, eventium_error_t **error);

/**
 * How long a stream may stay open. Default 300 s.
 *
 * Its own budget because a chat turn can legitimately run for minutes, and
 * the request timeout is the wrong ceiling for one.
 */
EVENTIUM_API eventium_status eventium_config_set_stream_timeout_ms(
    eventium_config_t *config, long milliseconds, eventium_error_t **error);

/** Maximum retries after the first attempt. Default 2. */
EVENTIUM_API eventium_status eventium_config_set_max_retries(
    eventium_config_t *config, int max_retries, eventium_error_t **error);

EVENTIUM_API eventium_status eventium_config_set_backoff_ms(
    eventium_config_t *config, long initial_ms, long max_ms, eventium_error_t **error);

/**
 * Follow redirects. OFF by default, and a cross-origin hop is NEVER followed
 * while a credential is set regardless of this setting -- the destination of a
 * redirect is chosen by the response, not by the caller, and that is how an
 * API key ends up in someone else's access log.
 */
EVENTIUM_API eventium_status eventium_config_set_follow_redirects(
    eventium_config_t *config, bool follow, eventium_error_t **error);

/**
 * A header added to every request.
 *
 * Refuses `X-Api-Key` and `Authorization`: a credential passed this way would
 * bypass redaction and the plaintext check.
 */
EVENTIUM_API eventium_status eventium_config_add_header(
    eventium_config_t *config, const char *name, const char *value,
    eventium_error_t **error);

/* ---- logging ---- */

typedef enum eventium_log_level {
    EVENTIUM_LOG_OFF = 0,
    EVENTIUM_LOG_WARN = 1,
    EVENTIUM_LOG_INFO = 2,
    EVENTIUM_LOG_DEBUG = 3
} eventium_log_level;

/**
 * Receive a log line. The text is already redacted: this library never passes
 * a credential to a sink, so a callback cannot leak one by accident.
 *
 * Called from whichever thread made the request. Keep it reentrant.
 */
typedef void (*eventium_log_fn)(eventium_log_level level, const char *message,
                                void *user_data);

EVENTIUM_API eventium_status eventium_config_set_logger(
    eventium_config_t *config, eventium_log_level level, eventium_log_fn callback,
    void *user_data, eventium_error_t **error);

/* ===================================================================== */
/* Client                                                                */
/* ===================================================================== */

typedef struct eventium_client eventium_client_t;

/**
 * Initialise process-wide state (the TLS backend). Call once, from one
 * thread, before the first client. Idempotent.
 */
EVENTIUM_API eventium_status eventium_global_init(eventium_error_t **error);

/** Release process-wide state. Call once, after the last client is freed. */
EVENTIUM_API void eventium_global_cleanup(void);

/**
 * Build a client. `config` is copied, so you may free it immediately and
 * reuse it for another client.
 *
 * You own `*out`; free it with `eventium_client_free`.
 */
EVENTIUM_API eventium_status eventium_client_new(
    const eventium_config_t *config, eventium_client_t **out, eventium_error_t **error);

/** Release a client. NULL is a no-op. Frees its connection pool. */
EVENTIUM_API void eventium_client_free(eventium_client_t *client);

/** The resolved base URL. Borrowed. */
EVENTIUM_API const char *eventium_client_base_url(const eventium_client_t *client);

/**
 * Whether a credential is configured -- not whether it is valid. Only a
 * request can establish that; see `eventium_verify_credential`.
 */
EVENTIUM_API bool eventium_client_is_authenticated(const eventium_client_t *client);

/* ---- the generic request ---- */

typedef struct eventium_request eventium_request_t;

/**
 * Describe a request. `method` is e.g. "GET"; `path` is an absolute gateway
 * path. You own `*out`.
 *
 * Every named operation below is a thin wrapper over this, and it is public
 * so an operation added to the contract after this release is still reachable
 * without waiting for a new version.
 */
EVENTIUM_API eventium_status eventium_request_new(
    const char *method, const char *path, eventium_request_t **out,
    eventium_error_t **error);

EVENTIUM_API void eventium_request_free(eventium_request_t *request);

/** Add a query parameter. Both strings are copied and percent-encoded. */
EVENTIUM_API eventium_status eventium_request_add_query(
    eventium_request_t *request, const char *name, const char *value,
    eventium_error_t **error);

/** Set the JSON request body from text. Copied. */
EVENTIUM_API eventium_status eventium_request_set_json_body(
    eventium_request_t *request, const char *json_text, eventium_error_t **error);

/** Add a per-request header. Credential headers are refused, as in the config. */
EVENTIUM_API eventium_status eventium_request_add_header(
    eventium_request_t *request, const char *name, const char *value,
    eventium_error_t **error);

/**
 * Sent as `Idempotency-Key`, and used by the retry decision.
 *
 * Without one, a non-idempotent request is NOT replayed on a transient
 * failure unless the server itself said `retryable: true`: the request may
 * already have been applied, and a silent duplicate is worse than a visible
 * error.
 */
EVENTIUM_API eventium_status eventium_request_set_idempotency_key(
    eventium_request_t *request, const char *key, eventium_error_t **error);

/** Sent as `X-Request-ID`; the gateway echoes it into error envelopes. */
EVENTIUM_API eventium_status eventium_request_set_request_id(
    eventium_request_t *request, const char *request_id, eventium_error_t **error);

/**
 * Return non-zero to abort. Polled during transfer, so a long request can be
 * cancelled from another thread without closing the client.
 */
typedef int (*eventium_cancel_fn)(void *user_data);

EVENTIUM_API eventium_status eventium_request_set_cancel(
    eventium_request_t *request, eventium_cancel_fn callback, void *user_data,
    eventium_error_t **error);

/**
 * Send a request and parse the response body.
 *
 * On EVENTIUM_OK you own `*out` (which may be NULL for an empty body) and
 * free it with `eventium_json_free`. On failure `*out` is untouched and
 * `*error` is set.
 */
EVENTIUM_API eventium_status eventium_send(
    eventium_client_t *client, const eventium_request_t *request,
    eventium_json_t **out, eventium_error_t **error);

/**
 * Send a request and return the raw body text, for a non-JSON response.
 * You own `*out`; free it with `eventium_string_free`.
 */
EVENTIUM_API eventium_status eventium_send_raw(
    eventium_client_t *client, const eventium_request_t *request,
    char **out, size_t *out_length, eventium_error_t **error);

/* ===================================================================== */
/* NDJSON streaming                                                      */
/* ===================================================================== */

/**
 * A pull iterator over an `application/x-ndjson` response.
 *
 * `POST /api/chat/stream` answers NDJSON -- one `eventium.chat.event.v1`
 * object per line -- not Server-Sent Events. Two properties shape this API:
 *
 *   - the HTTP status is 200 before the first event exists, so a failure
 *     arrives INSIDE the stream as an `error` event. A client that only
 *     checks the status reports a failed turn as a success with no content.
 *     `eventium_stream_next` surfaces that as EVENTIUM_ERR_STREAM.
 *   - the gateway accepts `Last-Event-ID`, so an interrupted stream can be
 *     resumed rather than re-run. `eventium_stream_last_event_id` is what you
 *     hand back.
 */
typedef struct eventium_stream eventium_stream_t;

/**
 * Open a stream. `last_event_id` may be NULL. The HTTP status is checked
 * before this returns, so an authentication or entitlement failure is an
 * error here rather than an empty stream.
 *
 * You own `*out`; free it with `eventium_stream_free`, which also closes the
 * connection -- that is how a turn is cancelled from the client side.
 */
EVENTIUM_API eventium_status eventium_stream_open(
    eventium_client_t *client, const char *path, const char *json_body,
    const char *last_event_id, eventium_stream_t **out, eventium_error_t **error);

/** Close and release a stream. NULL is a no-op. */
EVENTIUM_API void eventium_stream_free(eventium_stream_t *stream);

/**
 * Advance the stream.
 *
 * Returns EVENTIUM_OK with `*out` set to a BORROWED event -- valid only until
 * the next call to `eventium_stream_next` or until the stream is freed. Copy
 * anything you need to keep.
 *
 * Returns EVENTIUM_OK with `*out` set to NULL at end of stream.
 * Returns EVENTIUM_ERR_STREAM for an in-stream `error` event, for events out
 * of sequence order, and for a stream that ended without its terminal `done`
 * event -- a 200 is not evidence that a turn finished.
 */
EVENTIUM_API eventium_status eventium_stream_next(
    eventium_stream_t *stream, const eventium_json_t **out, eventium_error_t **error);

/**
 * Request cancellation. Safe to call from another thread. The in-flight
 * `eventium_stream_next` returns EVENTIUM_ERR_CANCELLED.
 */
EVENTIUM_API void eventium_stream_cancel(eventium_stream_t *stream);

/** The newest `event_id` seen, or "" -- pass it back to resume. Borrowed. */
EVENTIUM_API const char *eventium_stream_last_event_id(const eventium_stream_t *stream);

/** The turn's request id, or "". Borrowed. */
EVENTIUM_API const char *eventium_stream_request_id(const eventium_stream_t *stream);

/**
 * Whether a terminal event was seen. False after an early exit, which is the
 * honest reading of a partial answer: it was not finished, it was stopped.
 */
EVENTIUM_API bool eventium_stream_completed(const eventium_stream_t *stream);

/**
 * The incremental text of a `response.delta` event, or "" for any other
 * event. Borrowed, with the same lifetime as the event.
 */
EVENTIUM_API const char *eventium_event_text(const eventium_json_t *event);

/** The event's `type`, or "". Borrowed. */
EVENTIUM_API const char *eventium_event_type(const eventium_json_t *event);

/** Whether this event ends the stream (`done`, `error`, `request.cancelled`). */
EVENTIUM_API bool eventium_event_is_terminal(const eventium_json_t *event);

/* ===================================================================== */
/* Published operations                                                  */
/* ===================================================================== */

/*
 * One function per operation in the published developer contract, each a thin
 * wrapper over eventium_send. Named rather than generated so the ABI stays
 * small and stable, and so the set is auditable against the contract -- a test
 * checks every path below against the pinned document.
 *
 * Operations the platform implements but does not publish are absent. See
 * sdk/python/docs/API-SUPPORT-MATRIX.md, which governs every official SDK.
 *
 * On EVENTIUM_OK you own `*out` and free it with eventium_json_free.
 */

/* --- health and platform: no credential required --- */
EVENTIUM_API eventium_status eventium_health(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);
EVENTIUM_API eventium_status eventium_health_dependencies(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);
EVENTIUM_API eventium_status eventium_public_config(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);

/**
 * True when the gateway reported healthy.
 *
 * `/api/health` has answered both `{"status":"ok"}` and `{"ok":true}` across
 * releases, so both are accepted; anything else reads as not healthy rather
 * than being guessed at.
 */
EVENTIUM_API bool eventium_health_is_ok(const eventium_json_t *health);

/* --- identity --- */

/**
 * `GET /api/me/scopes` -- the contexts this credential can address.
 *
 * This is the project-discovery operation. The published contract has NO
 * /projects collection; addressable workspace, project and channel contexts
 * are what this returns.
 */
EVENTIUM_API eventium_status eventium_me_scopes(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);

/**
 * `GET /api/me/capabilities`. `workspace_id` may be NULL.
 *
 * Answers 404 for a scope the credential does not own, and 503 when the
 * entitlement authority is unreachable -- it fails closed, so do NOT read a
 * 503 as "no access".
 */
EVENTIUM_API eventium_status eventium_me_capabilities(
    eventium_client_t *c, const char *workspace_id, eventium_json_t **out,
    eventium_error_t **error);

/** Whether a capability document grants `capability`. */
EVENTIUM_API bool eventium_capabilities_allow(
    const eventium_json_t *document, const char *capability);

/**
 * Confirm the configured credential is accepted, cheaply.
 *
 * `*accepted` is false only for a genuine 401. Any other failure returns
 * non-OK, because "the gateway is down" and "your key is wrong" are different
 * answers, and collapsing them is how a service tells a user to rotate a key
 * that was fine.
 */
EVENTIUM_API eventium_status eventium_verify_credential(
    eventium_client_t *c, bool *accepted, eventium_error_t **error);

/* --- api keys --- */
EVENTIUM_API eventium_status eventium_api_keys_list(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);

/**
 * `POST /api/api-keys`. `scopes` may be NULL; otherwise `scope_count` entries.
 *
 * The response carries the secret, once and never again. Store it before
 * freeing the value, and do not log the whole response.
 */
EVENTIUM_API eventium_status eventium_api_keys_create(
    eventium_client_t *c, const char *name, const char *const *scopes,
    size_t scope_count, eventium_json_t **out, eventium_error_t **error);

EVENTIUM_API eventium_status eventium_api_keys_delete(
    eventium_client_t *c, const char *key_id, eventium_json_t **out,
    eventium_error_t **error);

/* --- webhooks --- */
EVENTIUM_API eventium_status eventium_webhook_event_types(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);
EVENTIUM_API eventium_status eventium_webhook_endpoints_list(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);

/**
 * Register a delivery destination.
 *
 * Refuses a plaintext http:// destination outside localhost: a delivery
 * carries tenant data and its signature.
 */
EVENTIUM_API eventium_status eventium_webhook_endpoint_create(
    eventium_client_t *c, const char *url, const char *const *events,
    size_t event_count, const char *description, eventium_json_t **out,
    eventium_error_t **error);

/** `active` may be NULL to leave it unchanged; so may `url` and `events`. */
EVENTIUM_API eventium_status eventium_webhook_endpoint_update(
    eventium_client_t *c, const char *endpoint_id, const char *url,
    const char *const *events, size_t event_count, const bool *active,
    eventium_json_t **out, eventium_error_t **error);

/** `hard` requests permanent removal; false deactivates, and is reversible. */
EVENTIUM_API eventium_status eventium_webhook_endpoint_delete(
    eventium_client_t *c, const char *endpoint_id, bool hard,
    eventium_json_t **out, eventium_error_t **error);

/** `limit` <= 0 omits the parameter. It is the contract's only paging control. */
EVENTIUM_API eventium_status eventium_webhook_deliveries(
    eventium_client_t *c, int limit, eventium_json_t **out, eventium_error_t **error);

/** `event_type` may be NULL for "webhook.test"; `data_json` and `endpoint_id` may be NULL. */
EVENTIUM_API eventium_status eventium_webhook_send_test(
    eventium_client_t *c, const char *event_type, const char *data_json,
    const char *endpoint_id, eventium_json_t **out, eventium_error_t **error);

/* --- chat --- */
EVENTIUM_API eventium_status eventium_chat_threads_list(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);

/**
 * Create a thread. `mode` may be NULL for "single". Every id may be NULL.
 *
 * `client_thread_id` is minted when NULL. The gateway stores it as the
 * thread's source_id, so re-sending the same value returns the existing
 * thread rather than creating a second one -- which is what makes a retried
 * create safe.
 */
EVENTIUM_API eventium_status eventium_chat_thread_create(
    eventium_client_t *c, const char *mode, const char *client_thread_id,
    const char *title, const char *workspace_id, const char *project_id,
    const char *channel_id, eventium_json_t **out, eventium_error_t **error);

/**
 * Create a thread, with a caller-supplied `Idempotency-Key`.
 *
 * Identical to eventium_chat_thread_create except that `idempotency_key` may
 * be given. The header is sent either way -- one is minted when this is NULL,
 * because the gateway requires it -- but only a key the CALLER chose makes
 * this SDK willing to retry the POST automatically, since only the caller can
 * re-send a value they know across a process boundary.
 */
EVENTIUM_API eventium_status eventium_chat_thread_create_ex(
    eventium_client_t *c, const char *mode, const char *client_thread_id,
    const char *title, const char *workspace_id, const char *project_id,
    const char *channel_id, const char *idempotency_key, eventium_json_t **out,
    eventium_error_t **error);

/**
 * Read the thread id out of an eventium_chat_thread_create response.
 *
 * Returns a pointer into `response`, valid until it is freed, or NULL.
 *
 * The gateway answers with an envelope -- {"schema_version": "1.0",
 * "thread": {..., "id": "<uuid>"}} -- so reading "id" off the outer object
 * yields nothing while nothing fails. Two official SDKs shipped exactly that
 * and handed back a null id from every successful create. This accepts the
 * envelope and the flat shape both.
 */
EVENTIUM_API const char *eventium_chat_thread_id(const eventium_json_t *response);

/**
 * Open a chat stream. `thread_id` is REQUIRED; `workspace_id` and
 * `last_event_id` may be NULL.
 *
 * `thread_id` became required in 0.1.6. A turn happens inside a thread, and
 * without one the gateway answers 422 naming it -- so the one-argument form
 * earlier documentation showed could not succeed. Create a thread first and
 * read its id with eventium_chat_thread_id.
 */
EVENTIUM_API eventium_status eventium_chat_stream(
    eventium_client_t *c, const char *message, const char *thread_id,
    const char *workspace_id, const char *last_event_id,
    eventium_stream_t **out, eventium_error_t **error);

/**
 * Open a chat stream with full control of the request body.
 *
 * `message` and `thread_id` are required; everything after them may be NULL.
 *
 *   mode               "auto" (the default), "write" or "rule". A DIFFERENT
 *                      closed set from thread creation's "single"/"multi" --
 *                      sending a thread mode here is a 422, so it is refused
 *                      locally. Optional server-side; NULL sends "auto".
 *   client_request_id  the turn's DURABLE EXECUTION IDENTITY, minted when
 *                      NULL. RE-SEND THE SAME VALUE TO RESUME: the gateway
 *                      uses it to tell a reconnect from a new turn, so a
 *                      reconnect carrying an unknown value makes the server
 *                      dispatch a SECOND execution instead of re-attaching --
 *                      a silent duplicate run, not a visible error.
 *   message_id         the UUID of message.id, minted when NULL. Required by
 *                      the server and not surfaced at the top level of the
 *                      published schema.
 *   context_json       a JSON object; context.agent_id must be a UUID.
 *   rule_json          a JSON object.
 *   idempotency_key    see eventium_chat_thread_create_ex.
 */
EVENTIUM_API eventium_status eventium_chat_stream_ex(
    eventium_client_t *c, const char *message, const char *thread_id,
    const char *mode, const char *client_request_id, const char *message_id,
    const char *workspace_id, const char *context_json, const char *rule_json,
    const char *last_event_id, const char *idempotency_key,
    eventium_stream_t **out, eventium_error_t **error);

/* --- mcp, skills, marketplace --- */
EVENTIUM_API eventium_status eventium_mcp_tools_list(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);
EVENTIUM_API eventium_status eventium_mcp_tool_install(
    eventium_client_t *c, const char *tool, const char *scope,
    eventium_json_t **out, eventium_error_t **error);

/**
 * Invoke an MCP tool over REST. `arguments_json` may be NULL.
 *
 * This is the gateway's REST facade, not an MCP protocol session. To speak
 * MCP, point an MCP client at `mcp_url` from `eventium_public_config`.
 */
EVENTIUM_API eventium_status eventium_mcp_tool_invoke(
    eventium_client_t *c, const char *tool, const char *arguments_json,
    eventium_json_t **out, eventium_error_t **error);

EVENTIUM_API eventium_status eventium_skills_list(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);
EVENTIUM_API eventium_status eventium_skill_install(
    eventium_client_t *c, const char *skill, const char *scope,
    eventium_json_t **out, eventium_error_t **error);

EVENTIUM_API eventium_status eventium_marketplace_listings(
    eventium_client_t *c, eventium_json_t **out, eventium_error_t **error);
EVENTIUM_API eventium_status eventium_marketplace_listing_create(
    eventium_client_t *c, const char *listing_json, eventium_json_t **out,
    eventium_error_t **error);

/**
 * Install a listing. `options_json` may be NULL.
 *
 * Answers 403 SUBSCRIPTION_REQUIRED while the commercial gate is closed; that
 * is an entitlement decision, not a client error.
 */
EVENTIUM_API eventium_status eventium_marketplace_install(
    eventium_client_t *c, const char *listing_id, const char *options_json,
    eventium_json_t **out, eventium_error_t **error);

/* --- documents, media, workspaces --- */

/**
 * Queue document intake (202). Pass exactly one of `content` or `url`.
 *
 * Queued is not ingested: poll the surface that owns the result rather than
 * assuming the document is retrievable when this returns.
 */
EVENTIUM_API eventium_status eventium_documents_ingest(
    eventium_client_t *c, const char *content, const char *url, const char *title,
    const char *workspace_id, const char *project_id, eventium_json_t **out,
    eventium_error_t **error);

/** Begin a media upload. `idempotency_key` may be NULL. */
EVENTIUM_API eventium_status eventium_media_upload_init(
    eventium_client_t *c, const char *descriptor_json, const char *idempotency_key,
    eventium_json_t **out, eventium_error_t **error);

/*
 * Both selections are POST. Measured 2026-12-11: PUT answers 405 method not
 * allowed, POST routes. Three of the eleven official SDKs sent PUT.
 */
EVENTIUM_API eventium_status eventium_workspace_select_agent(
    eventium_client_t *c, const char *workspace_id, const char *selection_json,
    eventium_json_t **out, eventium_error_t **error);

/** As above, with a caller-supplied key. See eventium_chat_thread_create_ex. */
EVENTIUM_API eventium_status eventium_workspace_select_agent_ex(
    eventium_client_t *c, const char *workspace_id, const char *selection_json,
    const char *idempotency_key, eventium_json_t **out, eventium_error_t **error);

/**
 * Select which Atlas memory a workspace reads and writes.
 *
 * Changes which memory authority answers, and never bypasses Atlas.
 */
EVENTIUM_API eventium_status eventium_workspace_select_memory(
    eventium_client_t *c, const char *workspace_id, const char *selection_json,
    eventium_json_t **out, eventium_error_t **error);

/** As above, with a caller-supplied key. See eventium_chat_thread_create_ex. */
EVENTIUM_API eventium_status eventium_workspace_select_memory_ex(
    eventium_client_t *c, const char *workspace_id, const char *selection_json,
    const char *idempotency_key, eventium_json_t **out, eventium_error_t **error);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* EVENTIUM_H */
