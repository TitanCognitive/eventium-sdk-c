/*
 * Error mapping and the retry rule.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The gateway speaks three error dialects and only the first is documented, so
 * each is pinned here against a body observed in production. A client that
 * understands one reports the other two as "unknown error".
 */

#include "harness.h"
#include "internal.h"

static eventium_error_t *from(int status, const char *body)
{
    return ev_error_from_response(status, body, body ? strlen(body) : 0, NULL, NULL,
                                  NULL);
}

static void test_canonical_envelope(void)
{
    eventium_error_t *error = from(403,
        "{\"error\":{\"code\":\"SUBSCRIPTION_REQUIRED\","
        "\"message\":\"This capability requires a paid plan\","
        "\"capability\":\"marketplace.install\",\"retryable\":false,"
        "\"request_id\":\"req_abc\","
        "\"details\":{\"required_plan\":\"pro\",\"missing\":[\"a\",\"b\"]}}}");
    EV_CHECK_INT(eventium_error_status(error), EVENTIUM_ERR_HTTP);
    EV_CHECK_INT(eventium_error_http_status(error), 403);
    EV_CHECK_STR(eventium_error_code(error), "SUBSCRIPTION_REQUIRED");
    EV_CHECK_STR(eventium_error_message(error), "This capability requires a paid plan");
    EV_CHECK_STR(eventium_error_capability(error), "marketplace.install");
    EV_CHECK_STR(eventium_error_request_id(error), "req_abc");
    EV_CHECK(!eventium_error_retryable(error));
    EV_CHECK(eventium_error_retryable_stated(error));
    EV_CHECK_STR(eventium_json_string(
                     eventium_json_path(eventium_error_details(error), "required_plan"),
                     NULL),
                 "pro");
    EV_CHECK_STR(eventium_json_string(
                     eventium_json_path(eventium_error_details(error), "missing.1"),
                     NULL),
                 "b");
    eventium_error_free(error);
}

static void test_flat_credential_dialect(void)
{
    /*
     * Emitted by the credential layer BEFORE any handler runs. Observed live
     * for every 401. There is no code and no envelope, so the message is all
     * there is -- and losing it leaves a caller with "HTTP 401" and nothing
     * to act on.
     */
    eventium_error_t *error = from(401, "{\"error\":\"Invalid API key\"}");
    EV_CHECK_INT(eventium_error_http_status(error), 401);
    EV_CHECK_STR(eventium_error_message(error), "Invalid API key");
    /* Clearly synthetic, so it is never mistaken for a code the server chose. */
    EV_CHECK_STR(eventium_error_code(error), "HTTP_401");
    EV_CHECK(!eventium_error_retryable(error));
    EV_CHECK(!eventium_error_retryable_stated(error));
    eventium_error_free(error);
}

static void test_framework_routing_dialect(void)
{
    /*
     * The framework's own shape for an unrouted path. "code" holds the
     * NUMERIC status, which is not a machine-readable code, so a number there
     * must not be promoted into one.
     */
    eventium_error_t *error = from(405,
        "{\"code\":405,\"message\":\"Method Not Allowed\"}");
    EV_CHECK_INT(eventium_error_http_status(error), 405);
    EV_CHECK_STR(eventium_error_message(error), "Method Not Allowed");
    EV_CHECK_STR(eventium_error_code(error), "HTTP_405");
    eventium_error_free(error);

    /* A STRING code is the server naming something, and is kept. */
    error = from(400, "{\"code\":\"BAD_REQUEST\",\"message\":\"nope\"}");
    EV_CHECK_STR(eventium_error_code(error), "BAD_REQUEST");
    eventium_error_free(error);
}

static void test_fallback_messages(void)
{
    eventium_error_t *error = from(500, "upstream exploded");
    EV_CHECK_STR(eventium_error_message(error), "upstream exploded");
    EV_CHECK_STR(eventium_error_code(error), "HTTP_500");
    eventium_error_free(error);

    error = from(502, "");
    EV_CHECK_STR(eventium_error_message(error), "HTTP 502");
    eventium_error_free(error);

    error = from(422, "{\"detail\":\"field required\"}");
    EV_CHECK_STR(eventium_error_message(error), "field required");
    eventium_error_free(error);

    error = from(400, "{\"error_description\":\"bad grant\"}");
    EV_CHECK_STR(eventium_error_message(error), "bad grant");
    eventium_error_free(error);

    /* A long body is truncated rather than carried whole into a message. */
    char big[2048];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    error = from(500, big);
    EV_CHECK(strlen(eventium_error_message(error)) <= 500);
    eventium_error_free(error);
}

static void test_redirect_is_named(void)
{
    /*
     * An unfollowed 3xx surfaced as a parse failure is one of the most
     * confusing things a client can report, because the response was
     * perfectly well formed.
     */
    eventium_error_t *error = ev_error_from_response(302, NULL, 0, NULL, NULL,
                                                     "https://elsewhere.example/login");
    EV_CHECK_STR(eventium_error_code(error), "UNEXPECTED_REDIRECT");
    EV_CHECK_CONTAINS(eventium_error_message(error), "https://elsewhere.example/login");
    EV_CHECK_CONTAINS(eventium_error_message(error), "does not follow");
    eventium_error_free(error);
}

static void test_retry_after(void)
{
    eventium_error_t *error = ev_error_from_response(429, "{}", 2, NULL, "30", NULL);
    EV_CHECK(eventium_error_retry_after_seconds(error) > 29.9);
    eventium_error_free(error);

    error = ev_error_from_response(429, "{}", 2, NULL, "  12  ", NULL);
    EV_CHECK(eventium_error_retry_after_seconds(error) > 11.9);
    eventium_error_free(error);

    /*
     * The HTTP-date form is deliberately ignored: acting on an absolute
     * timestamp means trusting the client clock, and a skewed clock turns a
     * polite wait into either a hot loop or a hang.
     */
    error = ev_error_from_response(429, "{}", 2, NULL,
                                   "Wed, 21 Oct 2026 07:28:00 GMT", NULL);
    EV_CHECK_INT((int)eventium_error_retry_after_seconds(error), -1);
    eventium_error_free(error);

    error = ev_error_from_response(429, "{}", 2, NULL, "-5", NULL);
    EV_CHECK_INT((int)eventium_error_retry_after_seconds(error), -1);
    eventium_error_free(error);

    error = ev_error_from_response(429, "{}", 2, NULL, NULL, NULL);
    EV_CHECK_INT((int)eventium_error_retry_after_seconds(error), -1);
    eventium_error_free(error);
}

static void test_request_id_header_and_body(void)
{
    eventium_error_t *error = ev_error_from_response(500, "{}", 2, "req_header", NULL,
                                                     NULL);
    EV_CHECK_STR(eventium_error_request_id(error), "req_header");
    eventium_error_free(error);

    /* The envelope wins, because the handler knows the id it logged. */
    const char *envelope =
        "{\"error\":{\"code\":\"X\",\"message\":\"y\",\"request_id\":\"req_body\"}}";
    error = ev_error_from_response(500, envelope, strlen(envelope), "req_header",
                                   NULL, NULL);
    EV_CHECK_STR(eventium_error_request_id(error), "req_body");
    eventium_error_free(error);
}

static void test_transient_defaults(void)
{
    static const int transient[] = {408, 425, 429, 500, 502, 503, 504};
    for (size_t i = 0; i < sizeof(transient) / sizeof(transient[0]); i++) {
        eventium_error_t *error = from(transient[i], "{}");
        EV_CHECK_MSG(eventium_error_retryable(error), "%d should default retryable",
                     transient[i]);
        eventium_error_free(error);
    }
    static const int permanent[] = {400, 401, 403, 404, 405, 409, 422};
    for (size_t i = 0; i < sizeof(permanent) / sizeof(permanent[0]); i++) {
        eventium_error_t *error = from(permanent[i], "{}");
        EV_CHECK_MSG(!eventium_error_retryable(error), "%d should not be retryable",
                     permanent[i]);
        eventium_error_free(error);
    }
}

static void test_retry_rule(void)
{
    /*
     * Three independent grounds, any one of which is enough: the method is
     * safe; the server stated retryable, being the only party that knows
     * whether its handler had an effect before failing; or the caller supplied
     * an idempotency key.
     */
    eventium_error_t *error = from(503, "{}");
    EV_CHECK(ev_should_retry_status(error, "GET", NULL));
    EV_CHECK(ev_should_retry_status(error, "HEAD", NULL));
    EV_CHECK(ev_should_retry_status(error, "OPTIONS", NULL));
    /* A 503 on a POST may well have been applied. A silent duplicate is
     * worse than a visible error. */
    EV_CHECK(!ev_should_retry_status(error, "POST", NULL));
    EV_CHECK(!ev_should_retry_status(error, "PATCH", NULL));
    EV_CHECK(!ev_should_retry_status(error, "DELETE", NULL));
    EV_CHECK(ev_should_retry_status(error, "POST", "idem-1"));
    eventium_error_free(error);

    /* The server saying retryable:true is enough on its own. */
    error = from(503, "{\"error\":{\"code\":\"BUSY\",\"message\":\"later\","
                      "\"retryable\":true}}");
    EV_CHECK(ev_should_retry_status(error, "POST", NULL));
    eventium_error_free(error);

    /*
     * Eventium uses 503 for permanent fail-closed gates as well as for
     * transient failure, so retryable:false on a 503 must be obeyed.
     */
    error = from(503, "{\"error\":{\"code\":\"ENTITLEMENT_AUTHORITY_UNREACHABLE\","
                      "\"message\":\"fail closed\",\"retryable\":false}}");
    EV_CHECK(!ev_should_retry_status(error, "GET", NULL));
    EV_CHECK(!ev_should_retry_status(error, "POST", "idem-1"));
    eventium_error_free(error);

    error = from(404, "{}");
    EV_CHECK(!ev_should_retry_status(error, "GET", NULL));
    eventium_error_free(error);

    EV_CHECK(!ev_should_retry_status(NULL, "GET", NULL));
}

static void test_connection_retry_rule(void)
{
    /* A transport failure never carries the server's statement, so only the
     * other two grounds remain. */
    EV_CHECK(ev_should_retry_connection("GET", NULL));
    EV_CHECK(ev_should_retry_connection("get", NULL));
    EV_CHECK(!ev_should_retry_connection("POST", NULL));
    EV_CHECK(ev_should_retry_connection("POST", "idem-1"));
    EV_CHECK(!ev_should_retry_connection("POST", ""));
}

static void test_backoff_is_jittered_and_bounded(void)
{
    eventium_config_t *config = NULL;
    EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);

    /*
     * Full jitter, not fixed exponential: synchronised clients that all back
     * off by the same amount retry in lockstep and rebuild the spike that
     * caused the failure.
     */
    long seen[64];
    bool varied = false;
    for (size_t i = 0; i < 64; i++) {
        seen[i] = ev_backoff_ms(config, 2, -1.0);
        EV_CHECK(seen[i] >= 0);
        EV_CHECK(seen[i] <= 8000);
        if (i > 0 && seen[i] != seen[0]) {
            varied = true;
        }
    }
    EV_CHECK_MSG(varied, "backoff is not jittered: 64 draws were identical");

    /* Retry-After is honoured, and capped so a hostile value cannot park a
     * caller for an hour. */
    EV_CHECK_INT(ev_backoff_ms(config, 0, 2.0), 2000);
    EV_CHECK(ev_backoff_ms(config, 0, 3600.0) <= 30000);

    eventium_config_free(config);
}

static void test_null_accessors(void)
{
    /* Every accessor takes NULL: a caller that passed no error slot still
     * reads them on the failure path. */
    EV_CHECK_INT(eventium_error_status(NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_error_http_status(NULL), 0);
    EV_CHECK_STR(eventium_error_code(NULL), "");
    EV_CHECK_STR(eventium_error_message(NULL), "");
    EV_CHECK_STR(eventium_error_request_id(NULL), "");
    EV_CHECK_STR(eventium_error_capability(NULL), "");
    EV_CHECK(!eventium_error_retryable(NULL));
    EV_CHECK(!eventium_error_retryable_stated(NULL));
    EV_CHECK(eventium_error_details(NULL) == NULL);
    EV_CHECK_INT((int)eventium_error_retry_after_seconds(NULL), -1);
    eventium_error_free(NULL);
}

static void test_status_names(void)
{
    /* Lowercase and underscored, so a name drops straight into a log line. */
    EV_CHECK_STR(eventium_status_name(EVENTIUM_OK), "ok");
    EV_CHECK_STR(eventium_status_name(EVENTIUM_ERR_CONFIG), "config");
    EV_CHECK_STR(eventium_status_name(EVENTIUM_ERR_INVALID_ARGUMENT),
                 "invalid_argument");
    EV_CHECK_STR(eventium_status_name(EVENTIUM_ERR_OUT_OF_MEMORY), "out_of_memory");
    EV_CHECK_STR(eventium_status_name(EVENTIUM_ERR_CONNECTION), "connection");
    EV_CHECK_STR(eventium_status_name(EVENTIUM_ERR_TIMEOUT), "timeout");
    EV_CHECK_STR(eventium_status_name(EVENTIUM_ERR_CANCELLED), "cancelled");
    EV_CHECK_STR(eventium_status_name(EVENTIUM_ERR_HTTP), "http");
    EV_CHECK_STR(eventium_status_name(EVENTIUM_ERR_RESPONSE), "response");
    EV_CHECK_STR(eventium_status_name(EVENTIUM_ERR_STREAM), "stream");
    /* An unknown value still produces something printable rather than NULL,
     * because this is called from inside format strings. */
    EV_CHECK_STR(eventium_status_name((eventium_status)999), "unknown");
}

static const ev_test_case cases[] = {
    {"canonical envelope", test_canonical_envelope},
    {"flat credential dialect", test_flat_credential_dialect},
    {"framework routing dialect", test_framework_routing_dialect},
    {"fallback messages", test_fallback_messages},
    {"redirect is named", test_redirect_is_named},
    {"retry-after parsing", test_retry_after},
    {"request id header and body", test_request_id_header_and_body},
    {"transient defaults", test_transient_defaults},
    {"retry rule", test_retry_rule},
    {"connection retry rule", test_connection_retry_rule},
    {"backoff jitter and bounds", test_backoff_is_jittered_and_bounded},
    {"null accessors", test_null_accessors},
    {"status names", test_status_names},
};

EV_TEST_MAIN(cases)
