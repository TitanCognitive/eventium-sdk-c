/*
 * An in-process HTTP server that stands in for the Eventium gateway.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The retry rule, redirect handling, header construction, error dialects and
 * the NDJSON pull iterator are all decided by what arrives on a socket. A
 * stubbed transport would test the stub, so this is a real server on a real
 * loopback port, and the SDK talks to it through the same libcurl path it
 * uses in production.
 *
 * Deliberately small: one connection at a time, one scripted response per
 * request, and every received request recorded for inspection.
 */

#ifndef EVENTIUM_MOCK_GATEWAY_H
#define EVENTIUM_MOCK_GATEWAY_H

#include <stdbool.h>
#include <stddef.h>

typedef struct ev_mock ev_mock_t;

/** One request the server received. */
typedef struct {
    char *method;
    char *target;       /* path and query, exactly as sent */
    char *headers;      /* the raw header block, for substring assertions */
    char *body;
    size_t body_len;
} ev_mock_request;

/**
 * Start a server on 127.0.0.1 with a kernel-assigned port. NULL on failure.
 */
ev_mock_t *ev_mock_start(void);

/** Stop the server and release everything. NULL is a no-op. */
void ev_mock_stop(ev_mock_t *mock);

/** The base URL to configure a client with, e.g. "http://127.0.0.1:54321". */
const char *ev_mock_base_url(const ev_mock_t *mock);

/**
 * Queue one response. Responses are served in the order queued.
 *
 * `extra_headers` may be NULL; otherwise it is appended verbatim and must use
 * CRLF line endings with a trailing CRLF.
 */
void ev_mock_push(ev_mock_t *mock, int status, const char *content_type,
                  const char *body, const char *extra_headers);

/**
 * Queue a response whose body is delivered as several chunks.
 *
 * This is how a streaming response actually arrives, and the split matters:
 * an event boundary that falls inside a chunk is the case that breaks a parser
 * which assumes one read is one line.
 */
void ev_mock_push_chunked(ev_mock_t *mock, int status, const char *content_type,
                          const char *const *pieces, size_t piece_count,
                          int delay_ms);

/**
 * Queue a response that closes the connection after `bytes` of the body,
 * without sending the rest. Used to produce a truncated stream.
 */
void ev_mock_push_truncated(ev_mock_t *mock, int status, const char *content_type,
                            const char *body, size_t bytes);

/** How many requests have been received. */
size_t ev_mock_request_count(const ev_mock_t *mock);

/** Request `index`, or NULL. Owned by the mock. */
const ev_mock_request *ev_mock_request_at(const ev_mock_t *mock, size_t index);

/** The last request, or NULL. */
const ev_mock_request *ev_mock_last(const ev_mock_t *mock);

/**
 * The value of one received header, or NULL. Case-insensitive on the name.
 * The returned string is owned by the caller.
 */
char *ev_mock_header(const ev_mock_request *request, const char *name);

/** Drop the recorded requests and any queued responses. */
void ev_mock_reset(ev_mock_t *mock);

#endif /* EVENTIUM_MOCK_GATEWAY_H */
