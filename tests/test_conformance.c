/*
 * The two chat operations against the contract the gateway actually enforces.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * WHY THIS FILE EXISTS. Every release through 0.1.5 built requests the gateway
 * refuses outright, and five green test files said otherwise. Measured against
 * production on 2026-12-11:
 *
 *   POST /api/chat/threads  no Idempotency-Key -> 422 VALIDATION_FAILED,
 *                                                details.field "Idempotency-Key"
 *                           with the header    -> 201, thread created
 *   POST /api/chat/stream   {"message": "<str>"} -> 422 "message must be an
 *                                                  object."
 *
 * Neither was visible offline, because the mock gateway read a request,
 * recorded it, and wrote back whatever the test had queued -- without looking
 * at a method, a path or a header. So these tests assert the WIRE: the bytes
 * and the header block that leave the process. A test that asserts only "the
 * call returned EVENTIUM_OK" against a mock that accepts anything is a test of
 * the mock.
 */

#include "harness.h"
#include "internal.h"
#include "mock_gateway.h"

/* ------------------------------------------------------------------ setup */

typedef struct {
    ev_mock_t *mock;
    eventium_client_t *client;
} fixture;

static void open_fixture(fixture *f)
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
        eventium_config_set_api_key(config, "evk_test_SECRET", &error)
            != EVENTIUM_OK ||
        eventium_config_set_max_retries(config, 0, &error) != EVENTIUM_OK ||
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

/** The real 201 envelope, which is NOT flat. See test_the_thread_id_is_read. */
static const char THREAD_CREATED[] =
    "{\"schema_version\":\"1.0\",\"thread\":{\"id\":"
    "\"8f14e45f-ceea-467a-9c9b-1e0a4d4b0b7c\",\"mode\":\"single\"}}";

/* ------------------------------------------- the derivation, and its control */

/*
 * A POSITIVE CONTROL on the instrument, and it is the first test on purpose.
 *
 * Every parameter in this contract is declared through a `$ref`. Code that
 * reads operation["parameters"] inline sees objects with no name, no `in` and
 * no `required`: it finds ZERO required headers and reports a clean result.
 * That is precisely how four releases shipped without the header.
 *
 * So an EMPTY derived set is a broken check, not a clean one -- and it would
 * leave every test below passing while enforcing nothing. Asserting the set is
 * non-empty, and that it contains the specific requirement production was
 * measured to enforce, is what keeps a silent regression in the resolver from
 * reading as success.
 */
static void test_the_required_set_is_derived_and_not_empty(void)
{
    size_t count = ev_mock_contract_requirement_count();
    EV_CHECK_MSG(count > 0,
                 "the mock derived ZERO required headers from the embedded "
                 "contract, so it enforces nothing and every conformance test "
                 "below is vacuous. Every parameter in that document is a "
                 "$ref; this is what an unresolved $ref looks like.");
    /* Five operations carry a required Idempotency-Key, so the floor is five
     * rather than one: a resolver that found exactly one would be broken in a
     * way "> 0" cannot see. */
    EV_CHECK_MSG(count >= 5, "only %zu requirements derived; the contract "
                             "marks Idempotency-Key required on five "
                             "operations", count);
}

static void test_the_guard_refuses_a_post_with_no_key(void)
{
    /*
     * THE CONTROL FOR THE GUARD ITSELF, sent over a raw socket because no
     * request built through the client can be missing the header any more.
     * Without this, the refusal branch never executes in any test and nobody
     * has ever seen it fire.
     *
     * The refusal is copied from the live response: 422, VALIDATION_FAILED,
     * the field named in details.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    char response[2048];
    static const char bytes[] =
        "POST /api/chat/threads HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 2\r\n"
        "\r\n"
        "{}";
    EV_CHECK_INT(ev_mock_raw_exchange(f.mock, bytes, response, sizeof(response)), 0);
    EV_CHECK_CONTAINS(response, "422");
    EV_CHECK_CONTAINS(response, "VALIDATION_FAILED");
    EV_CHECK_CONTAINS(response, "Idempotency-Key is required.");
    EV_CHECK_CONTAINS(response, "\"field\":\"Idempotency-Key\"");
    close_fixture(&f);
}

static void test_the_guard_refuses_an_unnamed_path_too(void)
{
    /*
     * The rule the CONTRACT CANNOT EXPRESS, and the reason rule 1 alone is not
     * enough. The contract marks Idempotency-Key required on five operations;
     * the gateway's IdempotencyService.claim defaults to required=True across
     * about fifty non-test call sites. An SDK conforming perfectly to the
     * published document would still omit the header on roughly twenty-five
     * enforced paths. /api/documents/ingest is one the contract does not name.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    char response[2048];
    static const char bytes[] =
        "POST /api/documents/ingest HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 2\r\n"
        "\r\n"
        "{}";
    EV_CHECK_INT(ev_mock_raw_exchange(f.mock, bytes, response, sizeof(response)), 0);
    EV_CHECK_CONTAINS(response, "422");
    EV_CHECK_CONTAINS(response, "\"field\":\"Idempotency-Key\"");
    close_fixture(&f);
}

static void test_a_safe_method_needs_no_key(void)
{
    /* The other half of the rule. If GET were refused too, the guard would be
     * asserting something production does not, and every read test would be
     * failing for a reason unrelated to the defect. */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 200, "application/json", "{\"items\":[]}", NULL);
    char response[2048];
    static const char bytes[] =
        "GET /api/chat/threads HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "\r\n";
    EV_CHECK_INT(ev_mock_raw_exchange(f.mock, bytes, response, sizeof(response)), 0);
    EV_CHECK_CONTAINS(response, "200");
    close_fixture(&f);
}

static void test_enforcement_can_be_switched_off(void)
{
    /*
     * What the OLD mock did, kept as a test rather than a memory.
     *
     * This is the behaviour that certified the defect through four releases:
     * the same non-conforming request, accepted. Keeping it executable means
     * the difference between the two mocks is a thing this suite demonstrates,
     * not a claim in a changelog.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_set_enforce_contract(f.mock, false);
    ev_mock_push(f.mock, 201, "application/json", THREAD_CREATED, NULL);
    char response[2048];
    static const char bytes[] =
        "POST /api/chat/threads HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 2\r\n"
        "\r\n"
        "{}";
    EV_CHECK_INT(ev_mock_raw_exchange(f.mock, bytes, response, sizeof(response)), 0);
    EV_CHECK_CONTAINS(response, "201");
    EV_CHECK_MSG(!strstr(response, "VALIDATION_FAILED"),
                 "enforcement was off, so the request should have been "
                 "accepted unexamined -- this is the old mock's behaviour");
    close_fixture(&f);
}

/* ------------------------------------------------- what the SDK sends now */

static void test_thread_create_sends_the_header(void)
{
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 201, "application/json", THREAD_CREATED, NULL);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    eventium_status status = eventium_chat_thread_create(
        f.client, NULL, NULL, "a title", NULL, NULL, NULL, &out, &error);
    EV_CHECK_INT(status, EVENTIUM_OK);
    if (status != EVENTIUM_OK) {
        EV_FAIL("thread create failed: %s", eventium_error_message(error));
    }
    const ev_mock_request *sent = ev_mock_last(f.mock);
    EV_CHECK_STR(sent ? sent->method : NULL, "POST");
    char *key = ev_mock_header(sent, "Idempotency-Key");
    EV_CHECK_MSG(key && *key,
                 "no Idempotency-Key on POST /api/chat/threads; production "
                 "answers 422 VALIDATION_FAILED for exactly this");
    /* A UUID, not a placeholder: 36 characters with dashes in the four
     * canonical positions. A key the gateway cannot parse is no better than
     * no key, and "something was sent" is a weaker claim than it looks. */
    if (key) {
        EV_CHECK_INT(strlen(key), 36);
        EV_CHECK_INT(key[8], '-');
        EV_CHECK_INT(key[13], '-');
        EV_CHECK_INT(key[18], '-');
        EV_CHECK_INT(key[23], '-');
    }
    free(key);
    eventium_json_free(out);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_a_caller_key_wins_over_the_minted_one(void)
{
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 201, "application/json", THREAD_CREATED, NULL);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_chat_thread_create_ex(
                     f.client, NULL, NULL, NULL, NULL, NULL, NULL,
                     "caller-chose-this", &out, &error),
                 EVENTIUM_OK);
    char *key = ev_mock_header(ev_mock_last(f.mock), "Idempotency-Key");
    EV_CHECK_STR(key, "caller-chose-this");
    free(key);
    eventium_json_free(out);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_a_get_carries_no_key(void)
{
    /*
     * An ABSENCE assertion, so it needs its reasoning stated rather than three
     * bare lines. This is not merely "we do not bother": a key on a safe
     * method asks the gateway to open an idempotency claim for a read, which
     * costs a record and means nothing, and the product's own web client
     * excludes GET and HEAD for the same reason. If this behaviour ever turned
     * out to be wrong the test would have to be DELETED rather than changed,
     * which is what marks it as encoding a decision.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 200, "application/json", "{\"items\":[]}", NULL);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_chat_threads_list(f.client, &out, &error), EVENTIUM_OK);
    char *key = ev_mock_header(ev_mock_last(f.mock), "Idempotency-Key");
    EV_CHECK_MSG(!key, "a GET carried an Idempotency-Key");
    free(key);
    eventium_json_free(out);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_the_minted_key_does_not_make_a_post_retryable(void)
{
    /*
     * THE REGRESSION THIS SDK CAME CLOSEST TO SHIPPING, and it is invisible in
     * any test that only looks at headers.
     *
     * ev_should_retry_status returns true when an idempotency key is present.
     * Now that a key is minted for EVERY unsafe request, feeding the effective
     * key to that predicate would silently begin auto-retrying POSTs on every
     * path -- including the roughly twenty-five where there is no evidence the
     * gateway holds a claim to deduplicate against, so a replay is a genuine
     * duplicate write rather than a safe one.
     *
     * Two responses are queued and ONE attempt must be made. If a future
     * change passes the effective key into the retry rule, the second response
     * gets consumed and this fails.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    eventium_config_t *config = NULL;
    eventium_error_t *cfg_error = NULL;
    (void)config;
    (void)cfg_error;
    ev_mock_push(f.mock, 503, "application/json",
                 "{\"error\":{\"code\":\"UPSTREAM\",\"message\":\"later\"}}", NULL);
    ev_mock_push(f.mock, 201, "application/json", THREAD_CREATED, NULL);
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;
    eventium_status status = eventium_chat_thread_create(
        f.client, NULL, NULL, NULL, NULL, NULL, NULL, &out, &error);
    EV_CHECK_INT(status, EVENTIUM_ERR_HTTP);
    EV_CHECK_MSG(ev_mock_request_count(f.mock) == 1,
                 "the POST was attempted %zu times. A MINTED key must not "
                 "make an unsafe method retryable -- only a caller-supplied "
                 "one, because only the caller can deliberately re-send a "
                 "value they know.",
                 ev_mock_request_count(f.mock));
    eventium_json_free(out);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_a_header_set_the_long_way_is_not_duplicated(void)
{
    /*
     * A caller may set the header with eventium_request_add_header rather than
     * with the setter. Request headers are appended AFTER the built-in ones, so
     * minting on top of one would send Idempotency-Key TWICE -- and the gateway
     * reads the first, which would be the minted value. The caller's deliberate
     * key would be silently overridden by a random one.
     *
     * Only reachable because the header became unconditional in 0.1.6: before
     * that, request->idempotency_key was NULL and the caller's single header
     * went out alone. A fix that introduces this is worse than the defect it
     * replaces, because it breaks a caller who was already doing it right.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 201, "application/json", THREAD_CREATED, NULL);

    eventium_request_t *request = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_request_new("POST", "/api/chat/threads", &request, &error),
                 EVENTIUM_OK);
    EV_CHECK_INT(eventium_request_set_json_body(request, "{}", &error), EVENTIUM_OK);
    EV_CHECK_INT(eventium_request_add_header(request, "Idempotency-Key",
                                             "set-the-long-way", &error),
                 EVENTIUM_OK);
    eventium_json_t *out = NULL;
    EV_CHECK_INT(eventium_send(f.client, request, &out, &error), EVENTIUM_OK);

    const ev_mock_request *sent = ev_mock_last(f.mock);
    /* Exactly one occurrence in the raw header block. */
    int seen = 0;
    if (sent && sent->headers) {
        for (const char *scan = sent->headers; (scan = strstr(scan, "dempotency-Key"));
             scan++) {
            seen++;
        }
    }
    EV_CHECK_MSG(seen == 1, "Idempotency-Key appears %d times in the header block",
                 seen);
    char *key = ev_mock_header(sent, "Idempotency-Key");
    EV_CHECK_STR(key, "set-the-long-way");
    free(key);

    eventium_json_free(out);
    eventium_request_free(request);
    eventium_error_free(error);
    close_fixture(&f);
}

/* ------------------------------------------------------- the stream body */

static void test_the_stream_body_carries_every_required_field(void)
{
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    ev_mock_push(f.mock, 200, "application/x-ndjson",
                 "{\"type\":\"done\",\"sequence\":1}\n", NULL);
    eventium_stream_t *stream = NULL;
    eventium_error_t *error = NULL;
    eventium_status status = eventium_chat_stream(
        f.client, "what do you know about Helios?",
        "8f14e45f-ceea-467a-9c9b-1e0a4d4b0b7c", NULL, NULL, &stream, &error);
    EV_CHECK_INT(status, EVENTIUM_OK);
    if (status != EVENTIUM_OK) {
        EV_FAIL("stream open failed: %s", eventium_error_message(error));
        eventium_error_free(error);
        close_fixture(&f);
        return;
    }
    const ev_mock_request *sent = ev_mock_last(f.mock);
    const char *body = sent ? sent->body : NULL;
    EV_CHECK_MSG(body != NULL, "no body was sent");
    if (body) {
        /*
         * The five fields the gateway requires, walked against production on
         * 2026-12-11 by fixing each 422 in turn. Through 0.1.5 this body was
         * {"message": "<text>"} and the first refusal was "message must be an
         * object."
         */
        EV_CHECK_CONTAINS(body, "\"schema_version\":\"1.0\"");
        EV_CHECK_CONTAINS(body, "\"thread_id\":\"8f14e45f-ceea-467a-9c9b-1e0a4d4b0b7c\"");
        EV_CHECK_CONTAINS(body, "\"client_request_id\"");
        EV_CHECK_CONTAINS(body, "\"mode\":\"auto\"");
        /* message is an OBJECT carrying a UUID id -- and message.id is NOT
         * surfaced at the top level of the published schema, so a reader of
         * the contract alone would not know to send it. */
        EV_CHECK_CONTAINS(body, "\"message\":{");
        EV_CHECK_CONTAINS(body, "\"content\":\"what do you know about Helios?\"");
        EV_CHECK_MSG(strstr(body, "\"message\":\"") == NULL,
                     "message was sent as a STRING: %s", body);

        eventium_json_t *parsed = NULL;
        if (eventium_json_parse(body, SIZE_MAX, &parsed, NULL) == EVENTIUM_OK) {
            const char *message_id =
                eventium_json_string(eventium_json_path(parsed, "message.id"), NULL);
            EV_CHECK_MSG(message_id && strlen(message_id) == 36,
                         "message.id is not a UUID: %s",
                         message_id ? message_id : "(absent)");
            const char *request_id = eventium_json_string(
                eventium_json_path(parsed, "client_request_id"), NULL);
            EV_CHECK_MSG(request_id && strlen(request_id) == 36,
                         "client_request_id is not a UUID: %s",
                         request_id ? request_id : "(absent)");
            /* TOP-LEVEL, not a member of message. Measured from the handler. */
            EV_CHECK_MSG(
                eventium_json_path(parsed, "message.client_request_id") == NULL,
                "client_request_id was nested inside message");
            eventium_json_free(parsed);
        } else {
            EV_FAIL("the body this SDK sent is not valid JSON: %s", body);
        }
    }
    char *key = ev_mock_header(sent, "Idempotency-Key");
    EV_CHECK_MSG(key && *key, "no Idempotency-Key on POST /api/chat/stream");
    free(key);
    eventium_stream_free(stream);
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_a_stream_without_a_thread_is_refused_locally(void)
{
    /*
     * thread_id was OPTIONAL through 0.1.5, which made the one-argument call
     * printed in this SDK's own README construct a request that cannot
     * succeed. Refusing locally spends no request and names the argument,
     * instead of returning a 422 the caller has to decode.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    eventium_stream_t *stream = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_chat_stream(f.client, "hello", NULL, NULL, NULL,
                                      &stream, &error),
                 EVENTIUM_ERR_INVALID_ARGUMENT);
    EV_CHECK_CONTAINS(eventium_error_message(error), "thread_id");
    EV_CHECK_MSG(ev_mock_request_count(f.mock) == 0,
                 "a request was sent for a call that cannot succeed");
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_the_thread_mode_is_refused_on_a_stream(void)
{
    /*
     * Adjacent operations, DIFFERENT closed enumerations. Thread creation
     * takes single/multi; a stream takes auto/write/rule. Sending one to the
     * other is a 422, and the names are similar enough that conflating them is
     * the obvious mistake to make.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    eventium_stream_t *stream = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_chat_stream_ex(
                     f.client, "hello", "8f14e45f-ceea-467a-9c9b-1e0a4d4b0b7c",
                     "single", NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                     &stream, &error),
                 EVENTIUM_ERR_INVALID_ARGUMENT);
    EV_CHECK_CONTAINS(eventium_error_message(error), "auto");
    EV_CHECK_MSG(ev_mock_request_count(f.mock) == 0,
                 "a request was sent with a mode the operation refuses");
    eventium_error_free(error);
    close_fixture(&f);
}

static void test_a_resumed_turn_reuses_the_client_request_id(void)
{
    /*
     * The resume mechanism, and the failure it prevents is SILENT. The gateway
     * uses client_request_id to tell a reconnect from a new turn, so a
     * reconnect carrying a fresh value makes the server DISPATCH A SECOND
     * EXECUTION instead of re-attaching -- a duplicate run that reports
     * nothing, rather than a visible error.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    static const char turn[] = "3f2b1c4d-5e6f-4a7b-8c9d-0e1f2a3b4c5d";
    ev_mock_push(f.mock, 200, "application/x-ndjson",
                 "{\"type\":\"done\",\"sequence\":1}\n", NULL);
    eventium_stream_t *stream = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK_INT(eventium_chat_stream_ex(
                     f.client, "resume me",
                     "8f14e45f-ceea-467a-9c9b-1e0a4d4b0b7c", "auto", turn, NULL,
                     NULL, NULL, NULL, "evt_17", NULL, &stream, &error),
                 EVENTIUM_OK);
    const ev_mock_request *sent = ev_mock_last(f.mock);
    if (sent && sent->body) {
        EV_CHECK_CONTAINS(sent->body, turn);
    }
    char *resume = ev_mock_header(sent, "Last-Event-ID");
    EV_CHECK_STR(resume, "evt_17");
    free(resume);
    eventium_stream_free(stream);
    eventium_error_free(error);
    close_fixture(&f);
}

/* ------------------------------------------------------- response shapes */

static void test_the_thread_id_is_read_out_of_the_envelope(void)
{
    /*
     * The gateway answers {"schema_version": "1.0", "thread": {...}}, and the
     * published contract declares NO schema for that 201 -- only the
     * description "ThreadV1" -- so the document cannot settle the shape and
     * reading the top level looks entirely reasonable. The java and kotlin
     * SDKs did exactly that and handed back a null id from every successful
     * create. Nothing threw, so nothing reported it.
     *
     * The fixture above is the REAL envelope on purpose: a flat fixture would
     * make this test pass with the defect present, which is the same failure
     * class as the mock that ignored headers.
     */
    eventium_json_t *enveloped = NULL;
    EV_CHECK_INT(eventium_json_parse(THREAD_CREATED, SIZE_MAX, &enveloped, NULL),
                 EVENTIUM_OK);
    EV_CHECK_STR(eventium_chat_thread_id(enveloped),
                 "8f14e45f-ceea-467a-9c9b-1e0a4d4b0b7c");
    /* Reading the top level is what the defect was; pinned so the difference
     * between the two readings stays visible. */
    EV_CHECK_MSG(eventium_json_get(enveloped, "id") == NULL,
                 "the fixture is FLAT, so this test would pass with the "
                 "envelope defect present and prove nothing");
    eventium_json_free(enveloped);

    /* The flat shape still works: several fixtures and some responses are
     * flat, and a helper that handled only the envelope would move the bug. */
    eventium_json_t *flat = NULL;
    EV_CHECK_INT(eventium_json_parse(
                     "{\"id\":\"8f14e45f-ceea-467a-9c9b-1e0a4d4b0b7c\"}",
                     SIZE_MAX, &flat, NULL),
                 EVENTIUM_OK);
    EV_CHECK_STR(eventium_chat_thread_id(flat),
                 "8f14e45f-ceea-467a-9c9b-1e0a4d4b0b7c");
    eventium_json_free(flat);

    EV_CHECK_MSG(eventium_chat_thread_id(NULL) == NULL, "NULL is not handled");
}

static void test_the_selections_are_posted(void)
{
    /*
     * POST, not PUT. Measured 2026-12-11: PUT answers 405 method not allowed,
     * POST routes. Three of the eleven official SDKs sent PUT; this one did
     * not, and that correctness was undefended until now -- nothing failed if
     * someone "fixed" it to PUT.
     */
    fixture f;
    open_fixture(&f);
    if (!f.client) {
        close_fixture(&f);
        return;
    }
    static const char workspace[] = "11111111-2222-4333-8444-555555555555";
    eventium_json_t *out = NULL;
    eventium_error_t *error = NULL;

    ev_mock_push(f.mock, 200, "application/json", "{\"ok\":true}", NULL);
    EV_CHECK_INT(eventium_workspace_select_agent(f.client, workspace,
                                                 "{\"agent_id\":\"a\"}", &out,
                                                 &error),
                 EVENTIUM_OK);
    EV_CHECK_STR(ev_mock_last(f.mock)->method, "POST");
    EV_CHECK_CONTAINS(ev_mock_last(f.mock)->target, "/agent-selection");
    char *key = ev_mock_header(ev_mock_last(f.mock), "Idempotency-Key");
    EV_CHECK_MSG(key && *key, "no Idempotency-Key on the agent selection");
    free(key);
    eventium_json_free(out);
    out = NULL;

    ev_mock_push(f.mock, 200, "application/json", "{\"ok\":true}", NULL);
    EV_CHECK_INT(eventium_workspace_select_memory_ex(
                     f.client, workspace, "{\"memory_id\":\"m\"}", "mine", &out,
                     &error),
                 EVENTIUM_OK);
    EV_CHECK_STR(ev_mock_last(f.mock)->method, "POST");
    EV_CHECK_CONTAINS(ev_mock_last(f.mock)->target, "/memory-selection");
    key = ev_mock_header(ev_mock_last(f.mock), "Idempotency-Key");
    EV_CHECK_STR(key, "mine");
    free(key);
    eventium_json_free(out);
    eventium_error_free(error);
    close_fixture(&f);
}

static const ev_test_case cases[] = {
    {"the required set is derived and not empty",
     test_the_required_set_is_derived_and_not_empty},
    {"the guard refuses a post with no key",
     test_the_guard_refuses_a_post_with_no_key},
    {"the guard refuses an unnamed path too",
     test_the_guard_refuses_an_unnamed_path_too},
    {"a safe method needs no key", test_a_safe_method_needs_no_key},
    {"enforcement can be switched off", test_enforcement_can_be_switched_off},
    {"thread create sends the header", test_thread_create_sends_the_header},
    {"a caller key wins over the minted one",
     test_a_caller_key_wins_over_the_minted_one},
    {"a get carries no key", test_a_get_carries_no_key},
    {"the minted key does not make a post retryable",
     test_the_minted_key_does_not_make_a_post_retryable},
    {"a header set the long way is not duplicated",
     test_a_header_set_the_long_way_is_not_duplicated},
    {"the stream body carries every required field",
     test_the_stream_body_carries_every_required_field},
    {"a stream without a thread is refused locally",
     test_a_stream_without_a_thread_is_refused_locally},
    {"the thread mode is refused on a stream",
     test_the_thread_mode_is_refused_on_a_stream},
    {"a resumed turn reuses the client request id",
     test_a_resumed_turn_reuses_the_client_request_id},
    {"the thread id is read out of the envelope",
     test_the_thread_id_is_read_out_of_the_envelope},
    {"the selections are posted", test_the_selections_are_posted},
};

EV_TEST_MAIN(cases)
