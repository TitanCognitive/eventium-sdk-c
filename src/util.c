/*
 * Buffers, strings and encoding.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Feature macro before any include: with -std=c11 the compiler defines
 * __STRICT_ANSI__, which hides getrandom() from glibc's headers on older
 * releases.
 */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#  define _DEFAULT_SOURCE 1
#endif

#include "internal.h"

#include <ctype.h>
#include <stdarg.h>

/* The platform CSPRNG, for ev_random_bytes at the bottom of this file. */
#if defined(_WIN32)
#  include <windows.h>
#  include <bcrypt.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
      defined(__NetBSD__)
#  include <stdlib.h>
#elif defined(__linux__)
#  include <errno.h>
#  include <sys/random.h>
#endif

/* ------------------------------------------------------------ dynamic buf */

void ev_buf_init(ev_buf *buf)
{
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void ev_buf_reset(ev_buf *buf)
{
    free(buf->data);
    ev_buf_init(buf);
}

static int ev_buf_reserve(ev_buf *buf, size_t extra)
{
    /* +1 so the buffer is always NUL-terminatable without another growth. */
    size_t needed = buf->len + extra + 1;
    if (needed <= buf->cap) {
        return 0;
    }
    size_t cap = buf->cap ? buf->cap : 64;
    while (cap < needed) {
        if (cap > SIZE_MAX / 2) {
            return -1;
        }
        cap *= 2;
    }
    char *grown = (char *)realloc(buf->data, cap);
    if (!grown) {
        return -1;
    }
    buf->data = grown;
    buf->cap = cap;
    return 0;
}

int ev_buf_append(ev_buf *buf, const char *bytes, size_t len)
{
    if (len == 0) {
        return 0;
    }
    if (ev_buf_reserve(buf, len) != 0) {
        return -1;
    }
    memcpy(buf->data + buf->len, bytes, len);
    buf->len += len;
    buf->data[buf->len] = '\0';
    return 0;
}

int ev_buf_append_str(ev_buf *buf, const char *text)
{
    return text ? ev_buf_append(buf, text, strlen(text)) : 0;
}

int ev_buf_append_char(ev_buf *buf, char c)
{
    return ev_buf_append(buf, &c, 1);
}

int ev_buf_printf(ev_buf *buf, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    va_list probe;
    va_copy(probe, args);
    int needed = vsnprintf(NULL, 0, format, probe);
    va_end(probe);
    if (needed < 0) {
        va_end(args);
        return -1;
    }
    if (ev_buf_reserve(buf, (size_t)needed) != 0) {
        va_end(args);
        return -1;
    }
    int written = vsnprintf(buf->data + buf->len, (size_t)needed + 1, format, args);
    va_end(args);
    if (written < 0) {
        return -1;
    }
    buf->len += (size_t)written;
    return 0;
}

char *ev_buf_release(ev_buf *buf)
{
    char *data = buf->data;
    if (!data) {
        /* An empty buffer still hands back an owned empty string, so callers
         * never have to distinguish "empty" from "failed". */
        data = (char *)calloc(1, 1);
    }
    ev_buf_init(buf);
    return data;
}

/* --------------------------------------------------------------- strings */

char *ev_strdup(const char *text)
{
    return text ? ev_strndup(text, strlen(text)) : NULL;
}

char *ev_strndup(const char *text, size_t len)
{
    if (!text) {
        return NULL;
    }
    char *copy = (char *)malloc(len + 1);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, text, len);
    copy[len] = '\0';
    return copy;
}

int ev_str_eq_ci(const char *a, const char *b)
{
    if (!a || !b) {
        return a == b;
    }
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (tolower(ca) != tolower(cb)) {
            return 0;
        }
    }
    return *a == '\0' && *b == '\0';
}

char *ev_trim(char *text)
{
    if (!text) {
        return NULL;
    }
    char *start = text;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != text) {
        memmove(text, start, strlen(start) + 1);
    }
    size_t len = strlen(text);
    while (len > 0 && isspace((unsigned char)text[len - 1])) {
        text[--len] = '\0';
    }
    return text;
}

char *ev_percent_encode(const char *text)
{
    if (!text) {
        return NULL;
    }
    static const char *hex = "0123456789ABCDEF";
    ev_buf out;
    ev_buf_init(&out);
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        unsigned char c = *p;
        /*
         * RFC 3986 unreserved only. Everything else is escaped, including '/'
         * and '?': a raw identifier interpolated into a path would otherwise
         * let "../" or "?hard=true" change which operation is called. A space
         * becomes %20 rather than '+', which is form encoding and wrong in a
         * path.
         */
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                          c == '_' || c == '~';
        int rc;
        if (unreserved) {
            rc = ev_buf_append_char(&out, (char)c);
        } else {
            char escape[3] = {'%', hex[(c >> 4) & 0xF], hex[c & 0xF]};
            rc = ev_buf_append(&out, escape, 3);
        }
        if (rc != 0) {
            ev_buf_reset(&out);
            return NULL;
        }
    }
    return ev_buf_release(&out);
}

/* ------------------------------------------------------------- redaction */

bool ev_header_is_secret(const char *name)
{
    /* The same list as the Python, TypeScript and Java SDKs, asserted equal
     * by a test: a value redacted in one language must be redacted in all. */
    static const char *const secrets[] = {
        "authorization", "x-api-key", "x-sandbox-secret", "cookie",
        "set-cookie", "x-csrf-token", "proxy-authorization", NULL,
    };
    for (size_t i = 0; secrets[i]; i++) {
        if (ev_str_eq_ci(name, secrets[i])) {
            return true;
        }
    }
    return false;
}

char *ev_mask(const char *value)
{
    if (!value) {
        return ev_strdup("[REDACTED]");
    }
    size_t len = strlen(value);
    if (len == 0) {
        return ev_strdup("[empty]");
    }
    ev_buf out;
    ev_buf_init(&out);
    /*
     * Keep a four-character prefix and the length. The length matters because
     * "the key I configured is 0 characters long" is the most common cause of
     * a 401 and cannot be read off a fully blanked value; the prefix lets two
     * different keys be told apart in a log without either being usable.
     */
    if (len > 4) {
        (void)ev_buf_append(&out, value, 4);
        (void)ev_buf_printf(&out, "...[redacted, len=%zu]", len);
    } else {
        (void)ev_buf_printf(&out, "[redacted, len=%zu]", len);
    }
    return ev_buf_release(&out);
}

/* --------------------------------------------------------------- logging */

void ev_log(const eventium_config_t *config, eventium_log_level level,
            const char *fmt, ...)
{
    if (!config || !config->log_fn || level > config->log_level ||
        config->log_level == EVENTIUM_LOG_OFF) {
        return;
    }
    /* Two passes rather than a fixed buffer: a redacted header map can be
     * long, and a truncated log line is worse than none when the point is to
     * show exactly what was sent. */
    va_list args;
    va_start(args, fmt);
    va_list probe;
    va_copy(probe, args);
    int needed = vsnprintf(NULL, 0, fmt, probe);
    va_end(probe);
    if (needed < 0) {
        va_end(args);
        return;
    }
    char *line = (char *)malloc((size_t)needed + 1);
    if (line) {
        (void)vsnprintf(line, (size_t)needed + 1, fmt, args);
        config->log_fn(level, line, config->log_user_data);
        free(line);
    }
    va_end(args);
}

/* ---------------------------------------------------------------- status */

const char *eventium_status_name(eventium_status status)
{
    switch (status) {
    case EVENTIUM_OK:                   return "ok";
    case EVENTIUM_ERR_CONFIG:           return "config";
    case EVENTIUM_ERR_INVALID_ARGUMENT: return "invalid_argument";
    case EVENTIUM_ERR_OUT_OF_MEMORY:    return "out_of_memory";
    case EVENTIUM_ERR_CONNECTION:       return "connection";
    case EVENTIUM_ERR_TIMEOUT:          return "timeout";
    case EVENTIUM_ERR_CANCELLED:        return "cancelled";
    case EVENTIUM_ERR_HTTP:             return "http";
    case EVENTIUM_ERR_RESPONSE:         return "response";
    case EVENTIUM_ERR_STREAM:           return "stream";
    default:                            return "unknown";
    }
}

const char *eventium_version(void)
{
    return EVENTIUM_VERSION_STRING;
}

const char *eventium_contract_version(void)
{
    return ev_contract_version_string;
}

const char *eventium_contract_json(void)
{
    return ev_contract_json;
}

void eventium_string_free(char *text)
{
    free(text);
}

/* ===================================================================== */
/* UUID                                                                  */
/* ===================================================================== */

/*
 * `client_thread_id` is minted here when the caller does not supply one. The
 * gateway stores it as the thread's source_id, so it IS an identity: resending
 * the same value returns the existing thread instead of creating a second one.
 *
 * That makes the quality of the random source a correctness property, not a
 * nicety, so every branch below is a real CSPRNG and the absence of one is an
 * error rather than a quiet downgrade to rand().
 */

int ev_random_bytes(unsigned char *out, size_t len)
{
    if (!out || len == 0) {
        return -1;
    }
#if defined(_WIN32)
    NTSTATUS rc = BCryptGenRandom(NULL, out, (ULONG)len,
                                  BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return BCRYPT_SUCCESS(rc) ? 0 : -1;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
      defined(__NetBSD__)
    arc4random_buf(out, len);
    return 0;
#elif defined(__linux__)
    size_t filled = 0;
    while (filled < len) {
        ssize_t got = getrandom(out + filled, len - filled, 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;      /* fall through to /dev/urandom below */
        }
        filled += (size_t)got;
    }
    if (filled == len) {
        return 0;
    }
    /* getrandom() is absent before Linux 3.17 and before glibc 2.25. */
    {
        FILE *source = fopen("/dev/urandom", "rb");
        if (!source) {
            return -1;
        }
        size_t read_bytes = fread(out, 1, len, source);
        fclose(source);
        return read_bytes == len ? 0 : -1;
    }
#else
    {
        FILE *source = fopen("/dev/urandom", "rb");
        if (!source) {
            return -1;
        }
        size_t read_bytes = fread(out, 1, len, source);
        fclose(source);
        return read_bytes == len ? 0 : -1;
    }
#endif
}

char *ev_uuid4(void)
{
    unsigned char bytes[16];
    if (ev_random_bytes(bytes, sizeof(bytes)) != 0) {
        return NULL;
    }
    /* RFC 4122 section 4.4: pin the version and variant bits. */
    bytes[6] = (unsigned char)((bytes[6] & 0x0Fu) | 0x40u);
    bytes[8] = (unsigned char)((bytes[8] & 0x3Fu) | 0x80u);

    static const char hex[] = "0123456789abcdef";
    char *text = (char *)malloc(37);
    if (!text) {
        return NULL;
    }
    size_t at = 0;
    for (size_t i = 0; i < sizeof(bytes); i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            text[at++] = '-';
        }
        text[at++] = hex[(bytes[i] >> 4) & 0x0Fu];
        text[at++] = hex[bytes[i] & 0x0Fu];
    }
    text[at] = '\0';
    return text;
}
