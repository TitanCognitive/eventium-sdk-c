/*
 * Configuration, validation and the retry policy's timing.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Every check here happens before any request is sent, so a misconfiguration
 * never consumes a retry budget or produces a confusing 401.
 */

/* nanosleep is POSIX.1b; without this it is not declared under -std=c11,
 * which is a strict-ISO mode. Must precede every include. */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 199309L
#endif

#include "internal.h"

#include <stdlib.h>
#include <time.h>

#define EV_DEFAULT_BASE_URL "https://api.eventium.ai"

/* ---------------------------------------------------------------- helpers */

/** Replace `*slot` with a copy of `value`. NULL clears it. */
static int ev_set_string(char **slot, const char *value)
{
    char *copy = NULL;
    if (value) {
        copy = ev_strdup(value);
        if (!copy) {
            return -1;
        }
        ev_trim(copy);
        if (*copy == '\0') {
            /* A blank value means "not set", which is what an unset
             * environment variable read with a default looks like. */
            free(copy);
            copy = NULL;
        }
    }
    free(*slot);
    *slot = copy;
    return 0;
}

/**
 * The same, but wipes the value being replaced.
 *
 * A plain free() leaves the old secret in released heap memory, where a later
 * allocation, a core dump or a heap inspection can still read it. That matters
 * more now that switching credentials means clearing one first.
 */
static int ev_set_secret(char **slot, const char *value)
{
    char *previous = *slot;
    *slot = NULL;
    if (ev_set_string(slot, value) != 0) {
        *slot = previous;
        return -1;
    }
    if (previous) {
        memset(previous, 0, strlen(previous));
        free(previous);
    }
    return 0;
}

/** Extract scheme and host from an absolute URL. Returns 0 on success. */
int ev_split_url(const char *url, char **scheme_out, char **host_out)
{
    const char *sep = strstr(url, "://");
    if (!sep || sep == url) {
        return -1;
    }
    char *scheme = ev_strndup(url, (size_t)(sep - url));
    if (!scheme) {
        return -1;
    }
    const char *host_start = sep + 3;
    size_t host_len = strcspn(host_start, "/?#");
    if (host_len == 0) {
        free(scheme);
        return -1;
    }
    /* Drop any userinfo and port: only the host decides localhost-ness. */
    char *authority = ev_strndup(host_start, host_len);
    if (!authority) {
        free(scheme);
        return -1;
    }
    char *at = strrchr(authority, '@');
    char *host_part = at ? at + 1 : authority;
    char *host = NULL;
    if (*host_part == '[') {
        char *close = strchr(host_part, ']');
        host = close ? ev_strndup(host_part, (size_t)(close - host_part) + 1)
                     : ev_strdup(host_part);
    } else {
        size_t len = strcspn(host_part, ":");
        host = ev_strndup(host_part, len);
    }
    free(authority);
    if (!host) {
        free(scheme);
        return -1;
    }
    *scheme_out = scheme;
    *host_out = host;
    return 0;
}

bool ev_host_is_local(const char *host)
{
    static const char *const locals[] = {
        "localhost", "127.0.0.1", "::1", "[::1]", "0.0.0.0", NULL,
    };
    for (size_t i = 0; locals[i]; i++) {
        if (ev_str_eq_ci(host, locals[i])) {
            return true;
        }
    }
    return false;
}

/**
 * Refuse to send a credential over plaintext, except to localhost.
 *
 * Checked whenever either the URL or the credential changes, so the two
 * cannot be set in an order that slips past it.
 */
static eventium_status ev_check_transport(const eventium_config_t *config,
                                          eventium_error_t **error)
{
    if (!config->base_url) {
        return EVENTIUM_OK;
    }
    bool has_credential = config->api_key || config->bearer_token;
    if (!has_credential) {
        return EVENTIUM_OK;
    }
    char *scheme = NULL;
    char *host = NULL;
    if (ev_split_url(config->base_url, &scheme, &host) != 0) {
        return EVENTIUM_OK; /* already rejected when the URL was set */
    }
    eventium_status status = EVENTIUM_OK;
    if (ev_str_eq_ci(scheme, "http") && !ev_host_is_local(host)) {
        status = ev_failf(error, EVENTIUM_ERR_CONFIG, "INSECURE_TRANSPORT",
                          "refusing to send an Eventium credential over plaintext "
                          "http:// to %s; use https://, or point the base URL at "
                          "localhost for a local gateway",
                          host);
    }
    free(scheme);
    free(host);
    return status;
}

/* ------------------------------------------------------------- lifecycle */

eventium_status eventium_config_new(eventium_config_t **out, eventium_error_t **error)
{
    if (!out) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_config_new requires an out pointer");
    }
    *out = NULL;
    eventium_config_t *config = (eventium_config_t *)calloc(1, sizeof(*config));
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory allocating a configuration");
    }
    config->base_url = ev_strdup(EV_DEFAULT_BASE_URL);
    if (!config->base_url) {
        free(config);
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory allocating a configuration");
    }
    config->connect_timeout_ms = 10000;
    config->request_timeout_ms = 60000;
    /* A chat turn can legitimately run for minutes, so a stream gets its own
     * budget rather than inheriting the request one. */
    config->stream_timeout_ms = 300000;
    config->max_retries = 2;
    config->backoff_initial_ms = 500;
    config->backoff_max_ms = 8000;
    config->retry_after_max_ms = 30000;
    config->follow_redirects = false;
    config->log_level = EVENTIUM_LOG_OFF;
    *out = config;
    return EVENTIUM_OK;
}

void eventium_config_free(eventium_config_t *config)
{
    if (!config) {
        return;
    }
    free(config->base_url);
    if (config->api_key) {
        /* Overwrite before releasing: a freed heap block is readable until it
         * is reused, and a credential is the one value worth the memset. */
        memset(config->api_key, 0, strlen(config->api_key));
        free(config->api_key);
    }
    if (config->bearer_token) {
        memset(config->bearer_token, 0, strlen(config->bearer_token));
        free(config->bearer_token);
    }
    for (size_t i = 0; i < config->header_count; i++) {
        free(config->headers[i].name);
        free(config->headers[i].value);
    }
    free(config->headers);
    free(config);
}

eventium_config_t *ev_config_clone(const eventium_config_t *source)
{
    if (!source) {
        return NULL;
    }
    eventium_config_t *copy = (eventium_config_t *)calloc(1, sizeof(*copy));
    if (!copy) {
        return NULL;
    }
    *copy = *source;
    copy->base_url = NULL;
    copy->api_key = NULL;
    copy->bearer_token = NULL;
    copy->headers = NULL;
    copy->header_count = 0;

    if ((source->base_url && !(copy->base_url = ev_strdup(source->base_url))) ||
        (source->api_key && !(copy->api_key = ev_strdup(source->api_key))) ||
        (source->bearer_token &&
         !(copy->bearer_token = ev_strdup(source->bearer_token)))) {
        eventium_config_free(copy);
        return NULL;
    }
    if (source->header_count > 0) {
        copy->headers = (ev_header *)calloc(source->header_count, sizeof(ev_header));
        if (!copy->headers) {
            eventium_config_free(copy);
            return NULL;
        }
        for (size_t i = 0; i < source->header_count; i++) {
            copy->headers[i].name = ev_strdup(source->headers[i].name);
            copy->headers[i].value = ev_strdup(source->headers[i].value);
            if (!copy->headers[i].name || !copy->headers[i].value) {
                copy->header_count = i + 1;
                eventium_config_free(copy);
                return NULL;
            }
        }
        copy->header_count = source->header_count;
    }
    return copy;
}

/* --------------------------------------------------------------- setters */

eventium_status eventium_config_from_env(eventium_config_t *config,
                                         eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_config_from_env requires a configuration");
    }
    const char *base_url = getenv("EVENTIUM_BASE_URL");
    if (base_url && *base_url) {
        eventium_status status = eventium_config_set_base_url(config, base_url, error);
        if (status != EVENTIUM_OK) {
            return status;
        }
    }
    const char *api_key = getenv("EVENTIUM_API_KEY");
    const char *bearer = getenv("EVENTIUM_BEARER_TOKEN");
    if (api_key && *api_key) {
        return eventium_config_set_api_key(config, api_key, error);
    }
    if (bearer && *bearer) {
        return eventium_config_set_bearer_token(config, bearer, error);
    }
    return EVENTIUM_OK;
}

eventium_status eventium_config_set_base_url(eventium_config_t *config,
                                             const char *base_url,
                                             eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    /*
     * Trim a COPY. The previous version cast away const and trimmed in
     * place, which silently modified the caller's buffer - a setter must
     * never write through a const parameter, and a caller passing a string
     * literal would have crashed.
     */
    char *trimmed = base_url ? ev_strdup(base_url) : NULL;
    if (base_url && !trimmed) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory setting the base URL");
    }
    if (trimmed) {
        ev_trim(trimmed);
    }
    const char *candidate = (trimmed && *trimmed) ? trimmed : EV_DEFAULT_BASE_URL;
    char *scheme = NULL;
    char *host = NULL;
    if (ev_split_url(candidate, &scheme, &host) != 0) {
        eventium_status status = ev_failf(
            error, EVENTIUM_ERR_CONFIG, "INVALID_BASE_URL",
            "the base URL must be an absolute http(s) URL, received \"%s\"", candidate);
        free(trimmed);
        return status;
    }
    bool ok_scheme = ev_str_eq_ci(scheme, "http") || ev_str_eq_ci(scheme, "https");
    free(scheme);
    free(host);
    if (!ok_scheme) {
        eventium_status status = ev_failf(
            error, EVENTIUM_ERR_CONFIG, "INVALID_BASE_URL",
            "the base URL must use http or https, received \"%s\"", candidate);
        free(trimmed);
        return status;
    }
    if (strpbrk(candidate, "?#")) {
        free(trimmed);
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "INVALID_BASE_URL",
                        "the base URL must not carry a query string or fragment");
    }
    char *copy = ev_strdup(candidate);
    free(trimmed);
    if (!copy) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory setting the base URL");
    }
    /* Trailing slashes are stripped so joining a path cannot double one. */
    size_t len = strlen(copy);
    while (len > 0 && copy[len - 1] == '/') {
        copy[--len] = '\0';
    }
    free(config->base_url);
    config->base_url = copy;
    return ev_check_transport(config, error);
}

eventium_status eventium_config_set_api_key(eventium_config_t *config,
                                            const char *api_key,
                                            eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    if (api_key && *api_key && config->bearer_token) {
        /*
         * Refused rather than silently swapped, which is what the Python and
         * Java SDKs do, with this message. The gateway accepts one credential
         * per request, and sending two makes which one authorised the call
         * unanswerable from the client side -- while dropping one quietly
         * means a caller can be authenticated as an identity they did not
         * choose.
         *
         * C needs the escape named, because its setters are incremental where
         * the other SDKs take both at construction.
         */
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "CONFIG",
                        "set either an API key or a bearer token, not both: the "
                        "gateway accepts one credential per request, and sending "
                        "two makes which one authorised the call unanswerable "
                        "from the client side. Call "
                        "eventium_config_set_bearer_token(config, NULL, NULL) "
                        "first to switch.");
    }
    if (ev_set_secret(&config->api_key, api_key) != 0) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory setting the API key");
    }
    return ev_check_transport(config, error);
}

eventium_status eventium_config_set_bearer_token(eventium_config_t *config,
                                                 const char *token,
                                                 eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    if (token && *token && config->api_key) {
        /* The mirror of eventium_config_set_api_key; see the reasoning there. */
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "CONFIG",
                        "set either an API key or a bearer token, not both: the "
                        "gateway accepts one credential per request, and sending "
                        "two makes which one authorised the call unanswerable "
                        "from the client side. Call "
                        "eventium_config_set_api_key(config, NULL, NULL) first "
                        "to switch.");
    }
    if (ev_set_secret(&config->bearer_token, token) != 0) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory setting the bearer token");
    }
    return ev_check_transport(config, error);
}

static eventium_status ev_set_timeout(long *slot, long milliseconds, long fallback,
                                      const char *name, eventium_error_t **error)
{
    if (milliseconds < 0) {
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "INVALID_TIMEOUT",
                        "%s must not be negative", name);
    }
    *slot = (milliseconds == 0) ? fallback : milliseconds;
    return EVENTIUM_OK;
}

eventium_status eventium_config_set_connect_timeout_ms(eventium_config_t *config,
                                                       long milliseconds,
                                                       eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    return ev_set_timeout(&config->connect_timeout_ms, milliseconds, 10000,
                          "the connect timeout", error);
}

eventium_status eventium_config_set_request_timeout_ms(eventium_config_t *config,
                                                       long milliseconds,
                                                       eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    return ev_set_timeout(&config->request_timeout_ms, milliseconds, 60000,
                          "the request timeout", error);
}

eventium_status eventium_config_set_stream_timeout_ms(eventium_config_t *config,
                                                      long milliseconds,
                                                      eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    return ev_set_timeout(&config->stream_timeout_ms, milliseconds, 300000,
                          "the stream timeout", error);
}

eventium_status eventium_config_set_max_retries(eventium_config_t *config,
                                                int max_retries,
                                                eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    if (max_retries < 0) {
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "INVALID_RETRIES",
                        "max_retries must be zero or more, received %d", max_retries);
    }
    config->max_retries = max_retries;
    return EVENTIUM_OK;
}

eventium_status eventium_config_set_backoff_ms(eventium_config_t *config,
                                               long initial_ms, long max_ms,
                                               eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    if (initial_ms <= 0 || max_ms <= 0) {
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "INVALID_BACKOFF",
                        "backoff values must be greater than zero");
    }
    if (max_ms < initial_ms) {
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "INVALID_BACKOFF",
                        "the backoff ceiling (%ld ms) must not be below the initial "
                        "backoff (%ld ms)", max_ms, initial_ms);
    }
    config->backoff_initial_ms = initial_ms;
    config->backoff_max_ms = max_ms;
    return EVENTIUM_OK;
}

eventium_status eventium_config_set_follow_redirects(eventium_config_t *config,
                                                     bool follow,
                                                     eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    config->follow_redirects = follow;
    return EVENTIUM_OK;
}

/** Shared by the config and per-request header setters. */
static eventium_status ev_add_header(ev_header **list, size_t *count,
                                     const char *name, const char *value,
                                     eventium_error_t **error)
{
    if (!name || !*name || !value) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a header needs a name and a value");
    }
    if (ev_str_eq_ci(name, "x-api-key") || ev_str_eq_ci(name, "authorization")) {
        /* A credential passed this way would bypass redaction and the
         * plaintext check. */
        return ev_failf(error, EVENTIUM_ERR_CONFIG, "CREDENTIAL_AS_HEADER",
                        "set the credential with eventium_config_set_api_key or "
                        "eventium_config_set_bearer_token, not as the \"%s\" header",
                        name);
    }
    ev_header *grown = (ev_header *)realloc(*list, (*count + 1) * sizeof(ev_header));
    if (!grown) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory adding a header");
    }
    *list = grown;
    grown[*count].name = ev_strdup(name);
    grown[*count].value = ev_strdup(value);
    if (!grown[*count].name || !grown[*count].value) {
        free(grown[*count].name);
        free(grown[*count].value);
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory adding a header");
    }
    (*count)++;
    return EVENTIUM_OK;
}

eventium_status eventium_config_add_header(eventium_config_t *config, const char *name,
                                           const char *value, eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    return ev_add_header(&config->headers, &config->header_count, name, value, error);
}

eventium_status eventium_config_set_logger(eventium_config_t *config,
                                           eventium_log_level level,
                                           eventium_log_fn callback, void *user_data,
                                           eventium_error_t **error)
{
    if (!config) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "a configuration is required");
    }
    config->log_level = callback ? level : EVENTIUM_LOG_OFF;
    config->log_fn = callback;
    config->log_user_data = user_data;
    return EVENTIUM_OK;
}

/* ---------------------------------------------------------------- timing */

long ev_backoff_ms(const eventium_config_t *config, int attempt,
                   double retry_after_seconds)
{
    if (retry_after_seconds >= 0.0) {
        double millis = retry_after_seconds * 1000.0;
        if (millis <= (double)config->retry_after_max_ms) {
            return (long)millis;
        }
        /* Blocking the caller for ten minutes is not politeness. */
    }
    long ceiling = config->backoff_initial_ms;
    for (int i = 0; i < attempt && i < 20; i++) {
        if (ceiling > config->backoff_max_ms / 2) {
            ceiling = config->backoff_max_ms;
            break;
        }
        ceiling *= 2;
    }
    if (ceiling > config->backoff_max_ms) {
        ceiling = config->backoff_max_ms;
    }
    /*
     * Full jitter -- uniform(0, ceiling) -- rather than equal jitter: with many
     * clients retrying the same outage, the uniform draw is what actually
     * spreads the second wave out instead of merely blurring it. rand() is
     * fine here; this is scheduling, not cryptography.
     */
    double fraction = (double)rand() / ((double)RAND_MAX + 1.0);
    return (long)(fraction * (double)ceiling);
}

void ev_sleep_ms(long milliseconds)
{
    if (milliseconds <= 0) {
        return;
    }
#if defined(_WIN32)
    extern void __stdcall Sleep(unsigned long);
    Sleep((unsigned long)milliseconds);
#else
    struct timespec request;
    request.tv_sec = milliseconds / 1000;
    request.tv_nsec = (milliseconds % 1000) * 1000000L;
    while (nanosleep(&request, &request) == -1) {
        /* Interrupted by a signal: finish the remaining time rather than
         * returning early, which would shorten the backoff. */
    }
#endif
}
