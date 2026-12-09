/*
 * Transport safety, secret redaction, path construction and the random source.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Every check here is about a way a credential or an identifier leaks or is
 * weakened, which is why they sit together rather than beside the feature each
 * belongs to.
 */

#include "harness.h"
#include "internal.h"

/* ------------------------------------------------------- plaintext refusal */

static void test_plaintext_with_credential_is_refused(void)
{
    eventium_config_t *config = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);

    /* A plaintext base URL with no credential is allowed: it may be a local
     * test gateway, and there is nothing to disclose. */
    EV_CHECK_INT(eventium_config_set_base_url(config, "http://192.168.1.10:8000",
                                              &error),
                 EVENTIUM_OK);
    eventium_error_free(error);
    error = NULL;

    /* Adding a credential to it must fail, not warn. */
    EV_CHECK_INT(eventium_config_set_api_key(config, "evk_live_secret", &error),
                 EVENTIUM_ERR_CONFIG);
    EV_CHECK_CONTAINS(eventium_error_message(error), "plaintext");
    eventium_error_free(error);
    error = NULL;

    /* And the reverse order must fail too, or the two could be set in an
     * order that slips past the check. */
    eventium_config_free(config);
    EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_api_key(config, "evk_live_secret", NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_base_url(config, "http://192.168.1.10:8000",
                                              &error),
                 EVENTIUM_ERR_CONFIG);
    eventium_error_free(error);
    eventium_config_free(config);
}

static void test_localhost_is_exempt(void)
{
    static const char *const local[] = {
        "http://localhost:8000", "http://127.0.0.1:8000", "http://[::1]:8000",
        "http://LOCALHOST:8000",
    };
    for (size_t i = 0; i < sizeof(local) / sizeof(local[0]); i++) {
        eventium_config_t *config = NULL;
        eventium_error_t *error = NULL;
        EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);
        EV_CHECK_MSG(eventium_config_set_base_url(config, local[i], &error)
                         == EVENTIUM_OK,
                     "%s refused: %s", local[i], eventium_error_message(error));
        eventium_error_free(error);
        error = NULL;
        EV_CHECK_MSG(eventium_config_set_api_key(config, "evk_test", &error)
                         == EVENTIUM_OK,
                     "%s + credential refused: %s", local[i],
                     eventium_error_message(error));
        eventium_error_free(error);
        eventium_config_free(config);
    }
}

static void test_credentials_are_mutually_exclusive(void)
{
    /*
     * Holding both and letting the header builder pick means the effective
     * identity depends on build order. Refusing is the only answer that
     * cannot surprise anyone.
     */
    eventium_config_t *config = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_base_url(config, "https://api.eventium.ai", NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_api_key(config, "evk_one", NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_bearer_token(config, "jwt_two", &error),
                 EVENTIUM_ERR_CONFIG);
    EV_CHECK_CONTAINS(eventium_error_message(error), "not both");
    /* The message must name the escape, because C's setters are incremental
     * where Python's and Java's take both at construction. */
    EV_CHECK_CONTAINS(eventium_error_message(error),
                      "eventium_config_set_api_key(config, NULL, NULL)");
    eventium_error_free(error);
    error = NULL;

    /* Switching works, in the order the message describes. */
    EV_CHECK_INT(eventium_config_set_api_key(config, NULL, &error), EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_bearer_token(config, "jwt_two", &error),
                 EVENTIUM_OK);
    eventium_error_free(error);
    error = NULL;

    /* And the mirror case is refused too, or the two setters could be called
     * in an order that slips past the check. */
    EV_CHECK_INT(eventium_config_set_api_key(config, "evk_one", &error),
                 EVENTIUM_ERR_CONFIG);
    EV_CHECK_CONTAINS(eventium_error_message(error),
                      "eventium_config_set_bearer_token(config, NULL, NULL)");
    eventium_error_free(error);
    eventium_config_free(config);
}

static void test_bad_base_urls(void)
{
    static const char *const bad[] = {
        "api.eventium.ai",              /* no scheme */
        "ftp://api.eventium.ai",        /* not HTTP */
        "https://",                     /* no host */
        "://api.eventium.ai",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        eventium_config_t *config = NULL;
        eventium_error_t *error = NULL;
        EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);
        EV_CHECK_MSG(eventium_config_set_base_url(config, bad[i], &error)
                         != EVENTIUM_OK,
                     "\"%s\" should be refused", bad[i]);
        eventium_error_free(error);
        eventium_config_free(config);
    }
}

/* -------------------------------------------------------------- redaction */

static void test_secret_header_names(void)
{
    /*
     * Redaction is by an allow-list of NAMES, not by trying to recognise a
     * secret: a pattern that spots "things that look like keys" fails open
     * the first time a format changes. This list matches the Python,
     * TypeScript and Java SDKs' exactly.
     */
    static const char *const secret[] = {
        "authorization", "Authorization", "AUTHORIZATION",
        "x-api-key", "X-Api-Key", "X-API-KEY",
        "x-sandbox-secret", "X-Sandbox-Secret",
        "cookie", "Cookie", "set-cookie", "Set-Cookie",
        "proxy-authorization", "Proxy-Authorization",
        "x-csrf-token", "X-CSRF-Token",
    };
    for (size_t i = 0; i < sizeof(secret) / sizeof(secret[0]); i++) {
        EV_CHECK_MSG(ev_header_is_secret(secret[i]), "%s must be redacted",
                     secret[i]);
    }
    static const char *const safe[] = {
        "content-type", "accept", "user-agent", "x-request-id",
        "idempotency-key", "retry-after", "last-event-id", "content-length",
        /* Near-misses, so the comparison is a whole-name match and not a
         * substring one. */
        "x-api-key-id", "authorizationx", "cookies",
    };
    for (size_t i = 0; i < sizeof(safe) / sizeof(safe[0]); i++) {
        EV_CHECK_MSG(!ev_header_is_secret(safe[i]), "%s must not be redacted",
                     safe[i]);
    }
    EV_CHECK(!ev_header_is_secret(""));
}

static void test_mask_is_not_reusable(void)
{
    char *masked = ev_mask("evk_live_0123456789abcdef0123456789abcdef");
    EV_CHECK(masked != NULL);
    /* The whole point: the fingerprint must not contain the secret. */
    EV_CHECK(strstr(masked, "0123456789abcdef") == NULL);
    EV_CHECK_CONTAINS(masked, "redacted");
    free(masked);

    /* A short value must not be rendered as itself with a prefix. */
    masked = ev_mask("abc");
    EV_CHECK(strstr(masked, "abc") == NULL);
    free(masked);

    masked = ev_mask("");
    EV_CHECK(masked != NULL);
    free(masked);
}

/** Captures everything the SDK logs, so a test can search it. */
typedef struct {
    char text[16384];
    size_t len;
} log_sink;

static void collect(eventium_log_level level, const char *message, void *user_data)
{
    log_sink *sink = (log_sink *)user_data;
    (void)level;
    size_t add = strlen(message);
    if (sink->len + add + 2 < sizeof(sink->text)) {
        memcpy(sink->text + sink->len, message, add);
        sink->len += add;
        sink->text[sink->len++] = '\n';
        sink->text[sink->len] = '\0';
    }
}

static void test_logger_never_sees_a_credential(void)
{
    log_sink sink;
    memset(&sink, 0, sizeof(sink));

    eventium_config_t *config = NULL;
    EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_base_url(config, "https://api.eventium.ai", NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_api_key(config, "evk_live_TOPSECRET123", NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_logger(config, EVENTIUM_LOG_DEBUG, collect,
                                            &sink, NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_add_header(config, "X-Webhook-Secret", "whsec_XYZ",
                                            NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_add_header(config, "X-Tenant",
                                            "not-a-secret-but-still-private", NULL),
                 EVENTIUM_OK);

    eventium_client_t *client = NULL;
    EV_CHECK_INT(eventium_client_new(config, &client, NULL), EVENTIUM_OK);
    eventium_config_free(config);

    /* Log something through the real request path, without a network call:
     * the DNS failure is irrelevant, the log content is the subject. */
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    (void)eventium_health(client, &out, &error);
    eventium_json_free(out);
    eventium_error_free(error);

    EV_CHECK_MSG(strstr(sink.text, "TOPSECRET123") == NULL,
                 "the api key reached the log: %s", sink.text);
    /*
     * No header VALUE is logged at all, secret or not -- a stronger property
     * than redacting the known-secret names, and the reason a header this
     * list has never heard of still cannot leak through the log. Both of
     * these are asserted so that starting to log header values would fail
     * here rather than ship.
     */
    EV_CHECK_MSG(strstr(sink.text, "whsec_XYZ") == NULL,
                 "a secret header value reached the log: %s", sink.text);
    EV_CHECK_MSG(strstr(sink.text, "not-a-secret-but-still-private") == NULL,
                 "a non-secret header value reached the log: %s", sink.text);
    /* What it DOES log: the request line and a masked credential. */
    EV_CHECK_CONTAINS(sink.text, "method=GET");
    EV_CHECK_CONTAINS(sink.text, "/api/health");
    EV_CHECK_CONTAINS(sink.text, "credential=X-Api-Key:");
    EV_CHECK_CONTAINS(sink.text, "redacted");
    eventium_client_free(client);
}

/* ------------------------------------------------------------------- paths */

static void test_percent_encoding(void)
{
    /*
     * Only RFC 3986 unreserved characters pass through. Space becomes %20,
     * NOT "+": form encoding is wrong inside a path, and leaving "/" alone
     * would defeat the whole point.
     */
    char *encoded = ev_percent_encode("a b/c?d#e&f=g");
    EV_CHECK_STR(encoded, "a%20b%2Fc%3Fd%23e%26f%3Dg");
    free(encoded);

    encoded = ev_percent_encode("safe-chars_.~09AZaz");
    EV_CHECK_STR(encoded, "safe-chars_.~09AZaz");
    free(encoded);

    /* Non-ASCII is encoded byte by byte, as UTF-8. */
    encoded = ev_percent_encode("caf\xC3\xA9");
    EV_CHECK_STR(encoded, "caf%C3%A9");
    free(encoded);
}

static void test_path_templates(void)
{
    EV_CHECK_STR(ev_path("health"), "/api/health");
    EV_CHECK_STR(ev_path("apiKeyItem"), "/api/api-keys/{key_id}");
    EV_CHECK(ev_path("nonexistent") == NULL);

    char *filled = ev_fill_path(ev_path("apiKeyItem"), "key_id", "key_123");
    EV_CHECK_STR(filled, "/api/api-keys/key_123");
    free(filled);

    /*
     * An identifier interpolated raw lets "../" or "?" change which
     * operation is called. This is the check that stops it.
     */
    filled = ev_fill_path(ev_path("apiKeyItem"), "key_id", "../../me/scopes");
    EV_CHECK_STR(filled, "/api/api-keys/..%2F..%2Fme%2Fscopes");
    free(filled);

    filled = ev_fill_path(ev_path("apiKeyItem"), "key_id", "x?hard=true");
    EV_CHECK_STR(filled, "/api/api-keys/x%3Fhard%3Dtrue");
    free(filled);

    filled = ev_fill_path(ev_path("marketplaceInstall"), "listing_id", "abc");
    EV_CHECK_STR(filled, "/api/marketplace/listings/abc/install");
    free(filled);

    /* A placeholder that is not there is a programming error, not a path. */
    EV_CHECK(ev_fill_path(ev_path("health"), "key_id", "x") == NULL);
    EV_CHECK(ev_fill_path(NULL, "key_id", "x") == NULL);
}

/* ------------------------------------------------------------------- uuid */

static void test_random_source(void)
{
    unsigned char first[32];
    unsigned char second[32];
    EV_CHECK_INT(ev_random_bytes(first, sizeof(first)), 0);
    EV_CHECK_INT(ev_random_bytes(second, sizeof(second)), 0);
    EV_CHECK_MSG(memcmp(first, second, sizeof(first)) != 0,
                 "two draws from the CSPRNG were identical");

    bool all_zero = true;
    for (size_t i = 0; i < sizeof(first); i++) {
        if (first[i] != 0) {
            all_zero = false;
        }
    }
    EV_CHECK_MSG(!all_zero, "the CSPRNG returned 32 zero bytes");
    EV_CHECK_INT(ev_random_bytes(NULL, 8), -1);
    EV_CHECK_INT(ev_random_bytes(first, 0), -1);
}

static void test_uuid4(void)
{
    /*
     * client_thread_id is minted with this, and the gateway stores it as the
     * thread's source_id -- so it IS an identity, and a weak one would be
     * guessable.
     */
    char *seen[64];
    for (size_t i = 0; i < 64; i++) {
        seen[i] = ev_uuid4();
        EV_CHECK(seen[i] != NULL);
        if (!seen[i]) {
            continue;
        }
        EV_CHECK_INT(strlen(seen[i]), 36);
        EV_CHECK_INT(seen[i][8], '-');
        EV_CHECK_INT(seen[i][13], '-');
        EV_CHECK_INT(seen[i][18], '-');
        EV_CHECK_INT(seen[i][23], '-');
        /* RFC 4122 section 4.4: version 4, variant 10xx. */
        EV_CHECK_INT(seen[i][14], '4');
        EV_CHECK_MSG(seen[i][19] == '8' || seen[i][19] == '9' ||
                         seen[i][19] == 'a' || seen[i][19] == 'b',
                     "variant nibble was '%c'", seen[i][19]);
        for (size_t at = 0; at < 36; at++) {
            if (at == 8 || at == 13 || at == 18 || at == 23) {
                continue;
            }
            char c = seen[i][at];
            EV_CHECK_MSG((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'),
                         "non-hex '%c' at %zu in %s", c, at, seen[i]);
        }
    }
    for (size_t i = 0; i < 64; i++) {
        for (size_t j = i + 1; j < 64; j++) {
            if (seen[i] && seen[j]) {
                EV_CHECK_MSG(strcmp(seen[i], seen[j]) != 0,
                             "duplicate uuid %s", seen[i]);
            }
        }
    }
    for (size_t i = 0; i < 64; i++) {
        free(seen[i]);
    }
}

static const ev_test_case cases[] = {
    {"plaintext with credential is refused", test_plaintext_with_credential_is_refused},
    {"localhost is exempt", test_localhost_is_exempt},
    {"credentials are mutually exclusive", test_credentials_are_mutually_exclusive},
    {"bad base urls", test_bad_base_urls},
    {"secret header names", test_secret_header_names},
    {"mask is not reusable", test_mask_is_not_reusable},
    {"logger never sees a credential", test_logger_never_sees_a_credential},
    {"percent encoding", test_percent_encoding},
    {"path templates", test_path_templates},
    {"random source", test_random_source},
    {"uuid4", test_uuid4},
};

EV_TEST_MAIN(cases)
