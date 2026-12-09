/*
 * The transport, against a real HTTP server on a loopback port.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The retry rule, redirect handling and header construction are all decided by
 * what arrives on a socket, so a stubbed transport would only test the stub.
 */

#include "harness.h"
#include "internal.h"
#include "mock_gateway.h"

/* ------------------------------------------------------------------ setup */

typedef struct {
    ev_mock_t *mock;
    eventium_client_t *client;
} fixture;

static void open_fixture(fixture *f, int max_retries)
{
    f->mock = ev_mock_start();
    if (!f->mock) {
        EV_FAIL("could not start the mock gateway");
        f->client = NULL;
        return;
    }
    eventium_config_t *config = NULL;
    eventium_error_t *error = NULL;
    if (eventium_config_new(&config, &error) != EVENTIUM_OK ||
        eventium_config_set_base_url(config, ev_mock_base_url(f->mock), &error)
            != EVENTIUM_OK ||
        /* Loopback, so a credential over http:// is allowed and the header
         * construction is still exercised. */
        eventium_config_set_api_key(config, "evk_test_SECRET", &error)
            != EVENTIUM_OK ||
        eventium_config_set_max_retries(config, max_retries, &error) != EVENTIUM_OK ||
        /* Short backoff: these tests are about the decision, not the wait. */
        eventium_config_set_backoff_ms(config, 1, 4, &error) != EVENTIUM_OK ||
        eventium_config_set_request_timeout_ms(config, 15000, &error) != EVENTIUM_OK ||
        eventium_client_new(config, &f->client, &error) != EVENTIUM_OK) {
        EV_FAIL("fixture setup failed: %s", eventium_error_message(error));
        f->client = NULL;
    }
    eventium_error_free(error);
    eventium_config_free(config);
}

static void close_fixture(fixture *f)
{
    eventium_client_free(f->client);
    ev_mock_stop(f->mock);
}

/* ------------------------------------------------------------------- tests */

static void test_request_shape(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 200, "application/json", "{\"status\":\"ok\"}", NULL);

    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_health(f.client, &out, &error), EVENTIUM_OK);
    EV_CHECK_STR(eventium_json_string(eventium_json_get(out, "status"), NULL), "ok");
    EV_CHECK(eventium_health_is_ok(out));
    eventium_json_free(out);
    eventium_error_free(error);

    const ev_mock_request *request = ev_mock_last(f.mock);
    EV_CHECK_INT(ev_mock_request_count(f.mock), 1);
    EV_CHECK_STR(request->method, "GET");
    EV_CHECK_STR(request->target, "/api/health");

    char *value = ev_mock_header(request, "x-api-key");
    EV_CHECK_STR(value, "evk_test_SECRET");
    free(value);

    value = ev_mock_header(request, "accept");
    EV_CHECK_STR(value, "application/json");
    free(value);

    value = ev_mock_header(request, "user-agent");
    EV_CHECK_CONTAINS(value, "libeventium/");
    free(value);

    /* No body, so no Content-Type: sending one on a GET is noise that some
     * gateways treat as a malformed request. */
    value = ev_mock_header(request, "content-type");
    EV_CHECK(value == NULL);
    free(value);

    /* curl's default Expect: 100-continue costs a round trip the gateway
     * does not use. */
    value = ev_mock_header(request, "expect");
    EV_CHECK(value == NULL);
    free(value);

    close_fixture(&f);
}

static void test_post_body_and_optional_headers(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 201, "application/json", "{\"id\":\"key_1\"}", NULL);

    eventium_request_t *request = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_request_new("POST", "/api/api-keys", &request, &error),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_request_set_json_body(request, "{\"name\":\"ci\"}", &error),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_request_set_idempotency_key(request, "idem-42", &error),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_request_set_request_id(request, "req-mine", &error),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_request_add_header(request, "X-Tenant", "acme", &error),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_request_add_query(request, "verbose", "yes", &error),
                 EVENTIUM_OK);

    eventium_json_t *out = NULL;
    EV_CHECK_INT(eventium_send(f.client, request, &out, &error), EVENTIUM_OK);
    EV_CHECK_STR(eventium_json_string(eventium_json_get(out, "id"), NULL), "key_1");
    eventium_json_free(out);
    eventium_request_free(request);
    eventium_error_free(error);

    const ev_mock_request *received = ev_mock_last(f.mock);
    EV_CHECK_STR(received->method, "POST");
    EV_CHECK_STR(received->target, "/api/api-keys?verbose=yes");
    EV_CHECK_STR(received->body, "{\"name\":\"ci\"}");

    char *value = ev_mock_header(received, "content-type");
    EV_CHECK_STR(value, "application/json");
    free(value);
    value = ev_mock_header(received, "idempotency-key");
    EV_CHECK_STR(value, "idem-42");
    free(value);
    value = ev_mock_header(received, "x-request-id");
    EV_CHECK_STR(value, "req-mine");
    free(value);
    value = ev_mock_header(received, "x-tenant");
    EV_CHECK_STR(value, "acme");
    free(value);
    value = ev_mock_header(received, "content-length");
    EV_CHECK_STR(value, "13");
    free(value);

    close_fixture(&f);
}

static void test_query_is_encoded(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 200, "application/json", "{}", NULL);

    eventium_request_t *request = NULL;
    EV_CHECK_INT(eventium_request_new("GET", "/api/me/capabilities", &request, NULL),
                 EVENTIUM_OK);
    /* A value that would otherwise add a parameter or change the path. */
    EV_CHECK_INT(eventium_request_add_query(request, "workspace_id",
                                             "a&b=c d/e", NULL),
                 EVENTIUM_OK);
    eventium_json_t *out = NULL;
    EV_CHECK_INT(eventium_send(f.client, request, &out, NULL), EVENTIUM_OK);
    eventium_json_free(out);
    eventium_request_free(request);

    EV_CHECK_STR(ev_mock_last(f.mock)->target,
                 "/api/me/capabilities?workspace_id=a%26b%3Dc%20d%2Fe");
    close_fixture(&f);
}

static void test_empty_body_is_not_an_error(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    /* 204 on a delete. An empty body is success with nothing to parse. */
    ev_mock_push(f.mock, 204, "application/json", "", NULL);

    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_api_keys_delete(f.client, "key_1", &out, &error),
                 EVENTIUM_OK);
    EV_CHECK(out == NULL);
    eventium_json_free(out);
    eventium_error_free(error);
    EV_CHECK_STR(ev_mock_last(f.mock)->method, "DELETE");
    close_fixture(&f);
}

static void test_error_dialects_end_to_end(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    /* The flat credential dialect, emitted before any handler runs. */
    ev_mock_push(f.mock, 401, "application/json", "{\"error\":\"Invalid API key\"}",
                 NULL);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_me_scopes(f.client, &out, &error), EVENTIUM_ERR_HTTP);
    EV_CHECK_INT(eventium_error_http_status(error), 401);
    EV_CHECK_STR(eventium_error_message(error), "Invalid API key");
    EV_CHECK(out == NULL);
    eventium_error_free(error);
    error = NULL;

    /* The canonical envelope, with the request id taken from the header. */
    ev_mock_push(f.mock, 403, "application/json",
                 "{\"error\":{\"code\":\"SUBSCRIPTION_REQUIRED\","
                 "\"message\":\"paid plan required\",\"retryable\":false}}",
                 NULL);
    EV_CHECK_INT(eventium_marketplace_listings(f.client, &out, &error),
                 EVENTIUM_ERR_HTTP);
    EV_CHECK_STR(eventium_error_code(error), "SUBSCRIPTION_REQUIRED");
    EV_CHECK_STR(eventium_error_request_id(error), "req_mock");
    eventium_error_free(error);
    error = NULL;

    /* The framework's routing error, whose "code" is the numeric status. */
    ev_mock_push(f.mock, 405, "application/json",
                 "{\"code\":405,\"message\":\"Method Not Allowed\"}", NULL);
    EV_CHECK_INT(eventium_skills_list(f.client, &out, &error), EVENTIUM_ERR_HTTP);
    EV_CHECK_STR(eventium_error_code(error), "HTTP_405");
    eventium_error_free(error);

    close_fixture(&f);
}

static void test_non_json_success_is_a_response_error(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    /* A 200 that is not JSON is not success: something is in front of the
     * gateway, and reporting it as an empty result would hide that. */
    ev_mock_push(f.mock, 200, "text/html", "<html>login</html>", NULL);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_health(f.client, &out, &error), EVENTIUM_ERR_RESPONSE);
    EV_CHECK(out == NULL);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_send_raw(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 200, "text/plain", "plain text body", NULL);
    eventium_request_t *request = NULL;
    EV_CHECK_INT(eventium_request_new("GET", "/api/health", &request, NULL),
                 EVENTIUM_OK);
    char *body = NULL;
    size_t length = 0;
    EV_CHECK_INT(eventium_send_raw(f.client, request, &body, &length, NULL),
                 EVENTIUM_OK);
    EV_CHECK_STR(body, "plain text body");
    EV_CHECK_INT(length, 15);
    eventium_string_free(body);
    eventium_request_free(request);
    close_fixture(&f);
}

/* ------------------------------------------------------------------ retries */

static void test_safe_method_is_retried(void)
{
    fixture f;
    open_fixture(&f, 2);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 503, "application/json", "{}", NULL);
    ev_mock_push(f.mock, 503, "application/json", "{}", NULL);
    ev_mock_push(f.mock, 200, "application/json", "{\"status\":\"ok\"}", NULL);

    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_health(f.client, &out, &error), EVENTIUM_OK);
    EV_CHECK_INT(ev_mock_request_count(f.mock), 3);
    eventium_json_free(out);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_unsafe_method_is_not_retried(void)
{
    fixture f;
    open_fixture(&f, 3);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    /*
     * A 503 on a POST may well have been applied before the failure. Retrying
     * without an idempotency key risks a silent duplicate, which is worse
     * than a visible error.
     */
    ev_mock_push(f.mock, 503, "application/json", "{}", NULL);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_skill_install(f.client, "atlas.recall", NULL, &out, &error),
                 EVENTIUM_ERR_HTTP);
    EV_CHECK_INT(ev_mock_request_count(f.mock), 1);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_idempotency_key_makes_a_post_retryable(void)
{
    fixture f;
    open_fixture(&f, 2);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 503, "application/json", "{}", NULL);
    ev_mock_push(f.mock, 200, "application/json", "{\"upload_id\":\"u1\"}", NULL);

    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_media_upload_init(f.client, "{\"filename\":\"a.png\"}",
                                             "idem-7", &out, &error),
                 EVENTIUM_OK);
    EV_CHECK_INT(ev_mock_request_count(f.mock), 2);
    /* The same key on the replay, or the server cannot deduplicate. */
    char *first = ev_mock_header(ev_mock_request_at(f.mock, 0), "idempotency-key");
    char *second = ev_mock_header(ev_mock_request_at(f.mock, 1), "idempotency-key");
    EV_CHECK_STR(first, "idem-7");
    EV_CHECK_STR(second, "idem-7");
    free(first);
    free(second);
    eventium_json_free(out);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_server_stated_retryable_overrides_the_method(void)
{
    fixture f;
    open_fixture(&f, 2);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    /* The server is the only party that knows whether its handler had an
     * effect before failing, so retryable:true is enough on its own. */
    ev_mock_push(f.mock, 503, "application/json",
                 "{\"error\":{\"code\":\"BUSY\",\"message\":\"later\","
                 "\"retryable\":true}}",
                 NULL);
    ev_mock_push(f.mock, 200, "application/json", "{\"ok\":true}", NULL);
    eventium_json_t *out = NULL;
    EV_CHECK_INT(eventium_skill_install(f.client, "atlas.recall", NULL, &out, NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(ev_mock_request_count(f.mock), 2);
    eventium_json_free(out);
    close_fixture(&f);
}

static void test_fail_closed_503_is_not_retried(void)
{
    fixture f;
    open_fixture(&f, 3);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    /*
     * Eventium answers 503 for a permanent fail-closed gate as well as for
     * transient failure, so retryable:false on a 503 must be obeyed. Retrying
     * it would be three wasted requests against a rate-limited key.
     */
    ev_mock_push(f.mock, 503, "application/json",
                 "{\"error\":{\"code\":\"ENTITLEMENT_AUTHORITY_UNREACHABLE\","
                 "\"message\":\"fail closed\",\"retryable\":false}}",
                 NULL);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_me_capabilities(f.client, NULL, &out, &error),
                 EVENTIUM_ERR_HTTP);
    EV_CHECK_INT(ev_mock_request_count(f.mock), 1);
    EV_CHECK_STR(eventium_error_code(error), "ENTITLEMENT_AUTHORITY_UNREACHABLE");
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_retries_are_bounded(void)
{
    fixture f;
    open_fixture(&f, 2);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    for (int i = 0; i < 6; i++) {
        ev_mock_push(f.mock, 503, "application/json", "{}", NULL);
    }
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_health(f.client, &out, &error), EVENTIUM_ERR_HTTP);
    /* max_retries counts RETRIES, so one attempt plus two. */
    EV_CHECK_INT(ev_mock_request_count(f.mock), 3);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_zero_retries_means_one_attempt(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 503, "application/json", "{}", NULL);
    ev_mock_push(f.mock, 200, "application/json", "{}", NULL);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_health(f.client, &out, &error), EVENTIUM_ERR_HTTP);
    EV_CHECK_INT(ev_mock_request_count(f.mock), 1);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_retry_after_is_honoured(void)
{
    fixture f;
    open_fixture(&f, 1);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 429, "application/json", "{}", "Retry-After: 0\r\n");
    ev_mock_push(f.mock, 200, "application/json", "{}", NULL);
    eventium_json_t *out = NULL;
    EV_CHECK_INT(eventium_health(f.client, &out, NULL), EVENTIUM_OK);
    EV_CHECK_INT(ev_mock_request_count(f.mock), 2);
    eventium_json_free(out);
    close_fixture(&f);
}

/* ---------------------------------------------------------------- redirects */

static void test_unfollowed_redirect_is_named(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    /*
     * The default. Following a redirect by default means a misconfigured
     * gateway can send a credential somewhere it was never meant to go, and
     * reporting the 302 as a parse failure would be baffling because the
     * response was well formed.
     */
    ev_mock_push(f.mock, 302, "text/html", "",
                 "Location: https://login.example/sso\r\n");
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_health(f.client, &out, &error), EVENTIUM_ERR_HTTP);
    EV_CHECK_STR(eventium_error_code(error), "UNEXPECTED_REDIRECT");
    EV_CHECK_CONTAINS(eventium_error_message(error), "https://login.example/sso");
    EV_CHECK_INT(ev_mock_request_count(f.mock), 1);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_same_origin_redirect_is_followed_when_enabled(void)
{
    ev_mock_t *mock = ev_mock_start();
    if (!mock) {
        EV_FAIL("could not start the mock gateway");
        return;
    }
    eventium_config_t *config = NULL;
    eventium_client_t *client = NULL;
    EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_base_url(config, ev_mock_base_url(mock), NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_api_key(config, "evk_test", NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_follow_redirects(config, true, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_client_new(config, &client, NULL), EVENTIUM_OK);
    eventium_config_free(config);

    char location[256];
    (void)snprintf(location, sizeof(location), "Location: %s/api/health/deps\r\n",
                   ev_mock_base_url(mock));
    ev_mock_push(mock, 307, "text/html", "", location);
    ev_mock_push(mock, 200, "application/json", "{\"status\":\"ok\"}", NULL);

    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_health(client, &out, &error), EVENTIUM_OK);
    EV_CHECK_INT(ev_mock_request_count(mock), 2);
    EV_CHECK_STR(ev_mock_request_at(mock, 1)->target, "/api/health/deps");
    /* The credential travels, because the origin has not changed. */
    char *value = ev_mock_header(ev_mock_request_at(mock, 1), "x-api-key");
    EV_CHECK_STR(value, "evk_test");
    free(value);
    eventium_json_free(out);
    eventium_error_free(error);

    eventium_client_free(client);
    ev_mock_stop(mock);
}

static void test_cross_origin_redirect_is_refused_even_when_following(void)
{
    ev_mock_t *primary = ev_mock_start();
    ev_mock_t *elsewhere = ev_mock_start();
    if (!primary || !elsewhere) {
        EV_FAIL("could not start two mock gateways");
        ev_mock_stop(primary);
        ev_mock_stop(elsewhere);
        return;
    }
    eventium_config_t *config = NULL;
    eventium_client_t *client = NULL;
    EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_base_url(config, ev_mock_base_url(primary), NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_api_key(config, "evk_test_SECRET", NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_follow_redirects(config, true, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_client_new(config, &client, NULL), EVENTIUM_OK);
    eventium_config_free(config);

    /*
     * Following a cross-origin redirect would hand the credential to whoever
     * controls the Location header. Opting into redirects is not opting into
     * that, so this is refused even with following enabled.
     */
    char location[256];
    (void)snprintf(location, sizeof(location), "Location: %s/api/health\r\n",
                   ev_mock_base_url(elsewhere));
    ev_mock_push(primary, 302, "text/html", "", location);
    ev_mock_push(elsewhere, 200, "application/json", "{\"status\":\"ok\"}", NULL);

    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_health(client, &out, &error), EVENTIUM_ERR_HTTP);
    EV_CHECK_INT(ev_mock_request_count(primary), 1);
    EV_CHECK_MSG(ev_mock_request_count(elsewhere) == 0,
                 "the credential was sent to another origin");
    /*
     * And the refusal says WHY. The generic "this client does not follow that
     * redirect" would be actively misleading here, because the caller just
     * enabled following.
     */
    EV_CHECK_STR(eventium_error_code(error), "CROSS_ORIGIN_REDIRECT_REFUSED");
    EV_CHECK_CONTAINS(eventium_error_message(error), "different origin");
    EV_CHECK_CONTAINS(eventium_error_message(error), ev_mock_base_url(elsewhere));
    EV_CHECK_INT(eventium_error_http_status(error), 302);
    eventium_json_free(out);
    eventium_error_free(error);

    eventium_client_free(client);
    ev_mock_stop(primary);
    ev_mock_stop(elsewhere);
}

/* --------------------------------------------------- cancellation, timeouts */

static int cancel_immediately(void *user_data)
{
    int *calls = (int *)user_data;
    (*calls)++;
    return 1;
}

static void test_cancel_callback(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    const char *pieces[] = {"{\"a\":1}", "{\"b\":2}"};
    ev_mock_push_chunked(f.mock, 200, "application/json", pieces, 2, 200);

    eventium_request_t *request = NULL;
    int calls = 0;
    EV_CHECK_INT(eventium_request_new("GET", "/api/health", &request, NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_request_set_cancel(request, cancel_immediately, &calls,
                                              NULL),
                 EVENTIUM_OK);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_send(f.client, request, &out, &error),
                 EVENTIUM_ERR_CANCELLED);
    EV_CHECK(calls > 0);
    eventium_json_free(out);
    eventium_error_free(error);
    eventium_request_free(request);
    close_fixture(&f);
}

static void test_timeout_is_reported_as_a_timeout(void)
{
    ev_mock_t *mock = ev_mock_start();
    if (!mock) {
        EV_FAIL("could not start the mock gateway");
        return;
    }
    eventium_config_t *config = NULL;
    eventium_client_t *client = NULL;
    EV_CHECK_INT(eventium_config_new(&config, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_base_url(config, ev_mock_base_url(mock), NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_request_timeout_ms(config, 150, NULL),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_config_set_max_retries(config, 0, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_client_new(config, &client, NULL), EVENTIUM_OK);
    eventium_config_free(config);

    const char *pieces[] = {"{\"a\":", "1}"};
    ev_mock_push_chunked(mock, 200, "application/json", pieces, 2, 600);

    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    /* A timeout is its own status: "the request took too long" and "the
     * gateway refused" call for different responses from a caller. */
    EV_CHECK_INT(eventium_health(client, &out, &error), EVENTIUM_ERR_TIMEOUT);
    eventium_json_free(out);
    eventium_error_free(error);

    eventium_client_free(client);
    ev_mock_stop(mock);
}

static void test_base_url_and_authentication_are_reported(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    EV_CHECK_STR(eventium_client_base_url(f.client), ev_mock_base_url(f.mock));
    EV_CHECK(eventium_client_is_authenticated(f.client));
    close_fixture(&f);
}

static void test_verify_credential_distinguishes_401_from_an_outage(void)
{
    fixture f;
    open_fixture(&f, 0);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    bool accepted = true;
    eventium_error_t *error = NULL;

    ev_mock_push(f.mock, 200, "application/json", "{\"scopes\":[]}", NULL);
    EV_CHECK_INT(eventium_verify_credential(f.client, &accepted, &error), EVENTIUM_OK);
    EV_CHECK(accepted);

    ev_mock_push(f.mock, 401, "application/json", "{\"error\":\"Invalid API key\"}",
                 NULL);
    EV_CHECK_INT(eventium_verify_credential(f.client, &accepted, &error), EVENTIUM_OK);
    EV_CHECK(!accepted);

    /*
     * A 503 is NOT an answer about the credential. Collapsing "the gateway is
     * down" into "your key is wrong" is how a service tells a user to rotate
     * a credential that was fine.
     */
    ev_mock_push(f.mock, 503, "application/json",
                 "{\"error\":{\"code\":\"UPSTREAM\",\"message\":\"down\","
                 "\"retryable\":false}}",
                 NULL);
    accepted = true;
    EV_CHECK_INT(eventium_verify_credential(f.client, &accepted, &error),
                 EVENTIUM_ERR_HTTP);
    EV_CHECK(!accepted);
    EV_CHECK_STR(eventium_error_code(error), "UPSTREAM");
    eventium_error_free(error);
    close_fixture(&f);
}

static const ev_test_case cases[] = {
    {"request shape", test_request_shape},
    {"post body and optional headers", test_post_body_and_optional_headers},
    {"query is encoded", test_query_is_encoded},
    {"empty body is not an error", test_empty_body_is_not_an_error},
    {"error dialects end to end", test_error_dialects_end_to_end},
    {"non-json success is a response error", test_non_json_success_is_a_response_error},
    {"send raw", test_send_raw},
    {"safe method is retried", test_safe_method_is_retried},
    {"unsafe method is not retried", test_unsafe_method_is_not_retried},
    {"idempotency key makes a post retryable",
     test_idempotency_key_makes_a_post_retryable},
    {"server-stated retryable overrides the method",
     test_server_stated_retryable_overrides_the_method},
    {"fail-closed 503 is not retried", test_fail_closed_503_is_not_retried},
    {"retries are bounded", test_retries_are_bounded},
    {"zero retries means one attempt", test_zero_retries_means_one_attempt},
    {"retry-after is honoured", test_retry_after_is_honoured},
    {"unfollowed redirect is named", test_unfollowed_redirect_is_named},
    {"same-origin redirect is followed when enabled",
     test_same_origin_redirect_is_followed_when_enabled},
    {"cross-origin redirect is refused even when following",
     test_cross_origin_redirect_is_refused_even_when_following},
    {"cancel callback", test_cancel_callback},
    {"timeout is reported as a timeout", test_timeout_is_reported_as_a_timeout},
    {"base url and authentication are reported",
     test_base_url_and_authentication_are_reported},
    {"verify_credential distinguishes 401 from an outage",
     test_verify_credential_distinguishes_401_from_an_outage},
};

EV_TEST_MAIN(cases)
