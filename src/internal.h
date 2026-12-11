/*
 * Internal declarations for libeventium. Not installed, not part of the ABI.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef EVENTIUM_INTERNAL_H
#define EVENTIUM_INTERNAL_H

#include "eventium/eventium.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- limits */

/*
 * Bounds, because every one of these is reached by network input. A JSON
 * parser without a depth cap turns `[[[[...]]]]` into a stack overflow, which
 * in a server is a crash triggered by a response rather than a parse error.
 */
#define EV_JSON_MAX_DEPTH 64
#define EV_MAX_REDIRECTS 5
#define EV_MAX_RESPONSE_BYTES (32u * 1024u * 1024u)
#define EV_MAX_LINE_BYTES (8u * 1024u * 1024u)

/* ------------------------------------------------------------ dynamic buf */

/** A growable byte buffer. `data` is always NUL-terminated when `len > 0`. */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} ev_buf;

void ev_buf_init(ev_buf *buf);
void ev_buf_reset(ev_buf *buf);
int ev_buf_append(ev_buf *buf, const char *bytes, size_t len);
int ev_buf_append_str(ev_buf *buf, const char *text);
int ev_buf_append_char(ev_buf *buf, char c);
int ev_buf_printf(ev_buf *buf, const char *format, ...);
/** Hand the buffer's storage to the caller and leave the buffer empty. */
char *ev_buf_release(ev_buf *buf);

/* --------------------------------------------------------------- strings */

char *ev_strdup(const char *text);
char *ev_strndup(const char *text, size_t len);
int ev_str_eq_ci(const char *a, const char *b);
/** Trim ASCII whitespace in place; returns the same pointer. */
char *ev_trim(char *text);
/** Percent-encode one path segment: `/` and `?` are escaped, space is %20. */
char *ev_percent_encode(const char *text);

/* ----------------------------------------------------------------- json */

struct ev_json_member;

struct eventium_json {
    eventium_json_type type;
    union {
        bool boolean;
        double number;
        char *string;
        struct {
            eventium_json_t **items;
            size_t len;
            size_t cap;
        } array;
        struct {
            struct ev_json_member *members;
            size_t len;
            size_t cap;
        } object;
    } as;
    /* Integers are kept exact so an id or a sequence number does not come
     * back as 1.0 and print as "1.0". */
    bool number_is_integral;
    int64_t integral;
};

struct ev_json_member {
    char *key;
    eventium_json_t *value;
};

eventium_json_t *ev_json_new(eventium_json_type type);
eventium_json_t *ev_json_new_string(const char *text);
eventium_json_t *ev_json_new_bool(bool value);
int ev_json_object_set(eventium_json_t *object, const char *key, eventium_json_t *value);
int ev_json_array_push(eventium_json_t *array, eventium_json_t *value);
int ev_json_write_buf(const eventium_json_t *value, ev_buf *out, int depth);

/* ---------------------------------------------------------------- errors */

struct eventium_error {
    eventium_status status;
    int http_status;
    char *code;
    char *message;
    char *request_id;
    char *capability;
    bool retryable;
    bool retryable_stated;
    double retry_after_seconds;
    eventium_json_t *details;
};

/** Build an error. Always returns a value or NULL on allocation failure. */
eventium_error_t *ev_error_new(eventium_status status, const char *code,
                               const char *fmt, ...);
/** Set `*slot` if it is non-NULL, otherwise free `error`. Returns `status`. */
eventium_status ev_fail(eventium_error_t **slot, eventium_error_t *error);
/** Shorthand: build and deliver in one call. */
eventium_status ev_failf(eventium_error_t **slot, eventium_status status,
                         const char *code, const char *fmt, ...);

/**
 * Map a non-2xx response onto a typed error, understanding all three dialects
 * the gateway emits. Only the canonical envelope is documented; the flat
 * `{"error": "..."}` from the credential layer and the framework's routing
 * error were found by probing production.
 */
eventium_error_t *ev_error_from_response(int http_status, const char *body,
                                         size_t body_len, const char *request_id_header,
                                         const char *retry_after_header,
                                         const char *location_header);

/* ---------------------------------------------------------------- config */

typedef struct {
    char *name;
    char *value;
} ev_header;

struct eventium_config {
    char *base_url;
    char *api_key;
    char *bearer_token;
    long connect_timeout_ms;
    long request_timeout_ms;
    long stream_timeout_ms;
    int max_retries;
    long backoff_initial_ms;
    long backoff_max_ms;
    long retry_after_max_ms;
    bool follow_redirects;
    ev_header *headers;
    size_t header_count;
    eventium_log_level log_level;
    eventium_log_fn log_fn;
    void *log_user_data;
};

eventium_config_t *ev_config_clone(const eventium_config_t *config);

/*
 * Split a URL into its scheme and host. Returns 0 on success; the caller owns
 * both strings. Shared rather than static so the webhook destination check and
 * the base_url check apply the SAME rule -- two copies is how one of them ends
 * up permitting plaintext.
 */
int ev_split_url(const char *url, char **scheme_out, char **host_out);

/** Whether a host is loopback, and therefore safe to address over http://. */
bool ev_host_is_local(const char *host);

/* --------------------------------------------------------------- logging */

void ev_log(const eventium_config_t *config, eventium_log_level level,
            const char *fmt, ...);

/**
 * Redact a header value if the name is credential-bearing.
 *
 * Redaction is by an allow-list of NAMES, not by trying to recognise a
 * secret: a pattern that spots "things that look like keys" fails open the
 * first time a format changes. The list matches the Python, TypeScript and
 * Java SDKs' exactly, and a test asserts that.
 */
bool ev_header_is_secret(const char *name);
/** Render a known credential as a short, non-reusable fingerprint. */
char *ev_mask(const char *value);

/* ------------------------------------------------------------------ uuid */

/**
 * Fill `out` with `len` cryptographically random bytes. Returns 0 on success.
 *
 * There is deliberately NO fallback to rand(): a predictable client_thread_id
 * is a predictable source_id, and the gateway treats that as the thread's
 * identity. Guessable identities are worse than a failed call, so this fails.
 */
int ev_random_bytes(unsigned char *out, size_t len);

/** Mint a RFC 4122 version 4 UUID. Caller frees. NULL if no CSPRNG. */
char *ev_uuid4(void);

/* ---------------------------------------------------------------- client */

struct eventium_client {
    eventium_config_t *config;
    void *pool;        /* ev_pool *, the libcurl handle pool */
};

/* --------------------------------------------------------------- request */

typedef struct {
    char *name;
    char *value;
} ev_query;

struct eventium_request {
    char *method;
    char *path;
    ev_query *query;
    size_t query_count;
    char *body;
    ev_header *headers;
    size_t header_count;
    char *idempotency_key;
    char *request_id;
    eventium_cancel_fn cancel_fn;
    void *cancel_user_data;
};

/* ------------------------------------------------------------- transport */

/** One completed HTTP exchange. */
typedef struct {
    long http_status;
    ev_buf body;
    char *request_id;        /* X-Request-Id, or NULL */
    char *retry_after;       /* Retry-After, or NULL */
    char *location;          /* Location, or NULL */
} ev_response;

void ev_response_init(ev_response *response);
void ev_response_reset(ev_response *response);

/**
 * Perform one HTTP exchange. No retries and no redirect following -- those are
 * decided by the caller, so the policy lives in one place.
 */
eventium_status ev_transport_perform(eventium_client_t *client, const char *url,
                                     const eventium_request_t *request,
                                     const char *accept,
                                     const char *idempotency_key,
                                     ev_response *out,
                                     eventium_error_t **error);

/** Build the absolute URL for a request, including its query string. */
char *ev_build_url(const char *base_url, const eventium_request_t *request);

/*
 * Build the outbound header list, credential included.
 *
 * Declared here, rather than kept static in client.c, because the streaming
 * transport needs the IDENTICAL headers. Two copies of this list is how a
 * stream ends up without the credential header, or with a stale one, long
 * after the unary path was fixed.
 *
 * `struct curl_slist` is left incomplete on purpose: internal.h does not pull
 * in curl.h, and a pointer to an incomplete type is all this declaration
 * needs.
 */
struct curl_slist;
/*
 * `idempotency_key` is the EFFECTIVE key for this exchange -- the caller's if
 * they set one, otherwise the value minted once per logical call by the layer
 * above. It is a parameter rather than a read of `request->idempotency_key`
 * for one load-bearing reason: the retry predicates below take the request's
 * own key, and only a CALLER-supplied key may make an unsafe method
 * retryable. Passing a minted key into those would start auto-retrying POSTs
 * on every path, where a replay is a genuine duplicate write rather than a
 * deduplicated one. Keeping the two values in separate places is what makes
 * that impossible to do by accident.
 */
struct curl_slist *ev_build_headers(const eventium_client_t *client,
                                    const eventium_request_t *request,
                                    const char *accept,
                                    const char *idempotency_key,
                                    bool *out_of_memory);

/**
 * Whether `method` is safe -- GET, HEAD or OPTIONS -- so that a replay cannot
 * create a second effect. The one copy of that set, used both by the retry
 * rule and by the transport's decision to send an `Idempotency-Key`.
 */
bool ev_method_is_safe(const char *method);

/** Whether a failed exchange may be retried. The one copy of that rule. */
bool ev_should_retry_status(const eventium_error_t *error, const char *method,
                            const char *idempotency_key);
bool ev_should_retry_connection(const char *method, const char *idempotency_key);
/** Backoff in milliseconds for a 0-based retry index, with full jitter. */
long ev_backoff_ms(const eventium_config_t *config, int attempt,
                   double retry_after_seconds);
void ev_sleep_ms(long milliseconds);

/* ---------------------------------------------------------------- stream */

eventium_status ev_stream_open_internal(eventium_client_t *client, const char *path,
                                        const char *json_body,
                                        const char *last_event_id,
                                        const char *idempotency_key,
                                        eventium_stream_t **out,
                                        eventium_error_t **error);

/* -------------------------------------------------------------- contract */

extern const char ev_contract_json[];
extern const char ev_contract_version_string[];
extern const size_t ev_contract_path_count;

/* ------------------------------------------------------------ operations */

/** Shared helper: send `method path` with an optional JSON body. */
eventium_status ev_call(eventium_client_t *client, const char *method,
                        const char *path, const char *json_body,
                        eventium_json_t **out, eventium_error_t **error);

/** One entry of the path table. */
typedef struct {
    const char *name;
    const char *path;
} ev_path_entry;

/**
 * Every path this SDK knows, named once.
 *
 * Exposed for the contract-coverage test, which asserts each entry is present
 * in the pinned OpenAPI document and that this table matches the Python,
 * TypeScript and Java tables. A typo cannot reach a release.
 */
extern const ev_path_entry ev_paths[];
extern const size_t ev_path_count;

/** Look up a path by its table name. NULL if absent. */
const char *ev_path(const char *name);

/**
 * Fill one `{name}` placeholder, percent-encoding the value.
 *
 * An identifier interpolated raw lets `../` or `?` change which operation is
 * called. Caller frees; NULL on allocation failure or a rejected value.
 */
char *ev_fill_path(const char *template_path, const char *name, const char *value);

#endif /* EVENTIUM_INTERNAL_H */
