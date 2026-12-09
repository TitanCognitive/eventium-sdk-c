/*
 * The JSON parser and serialiser.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Hand-written, so it is tested as a parser rather than trusted as a library:
 * every case here is something a gateway response can actually contain.
 */

#include "harness.h"
#include "internal.h"

static eventium_json_t *parse(const char *text)
{
    eventium_json_t *value = NULL;
    eventium_error_t *error = NULL;
    eventium_status status = eventium_json_parse(text, SIZE_MAX, &value, &error);
    if (status != EVENTIUM_OK) {
        EV_FAIL("parse failed for %s: %s", text, eventium_error_message(error));
        eventium_error_free(error);
        return NULL;
    }
    return value;
}

static void expect_refused(const char *text, const char *why)
{
    eventium_json_t *value = NULL;
    eventium_error_t *error = NULL;
    eventium_status status = eventium_json_parse(text, SIZE_MAX, &value, &error);
    EV_CHECK_MSG(status != EVENTIUM_OK, "%s should be refused (%s)", text, why);
    eventium_json_free(value);
    eventium_error_free(error);
}

static void test_scalars(void)
{
    eventium_json_t *value = parse("null");
    EV_CHECK_INT(eventium_json_type_of(value), EVENTIUM_JSON_NULL);
    eventium_json_free(value);

    value = parse("true");
    EV_CHECK_INT(eventium_json_type_of(value), EVENTIUM_JSON_BOOL);
    EV_CHECK(eventium_json_bool(value, false));
    eventium_json_free(value);

    value = parse("\"text\"");
    EV_CHECK_STR(eventium_json_string(value, NULL), "text");
    eventium_json_free(value);

    /* A fallback means a caller never has to NULL-check before strcmp. */
    value = parse("123");
    EV_CHECK_STR(eventium_json_string(value, "fallback"), "fallback");
    eventium_json_free(value);
}

static void test_integers_stay_exact(void)
{
    /*
     * An id or a sequence number must not come back as a double and print as
     * "1.0". Sequence ordering in the chat stream depends on this.
     */
    eventium_json_t *value = parse("9007199254740993");
    EV_CHECK_INT(eventium_json_int(value, 0), 9007199254740993LL);
    char *text = NULL;
    EV_CHECK_INT(eventium_json_write(value, &text, NULL), EVENTIUM_OK);
    EV_CHECK_STR(text, "9007199254740993");
    eventium_string_free(text);
    eventium_json_free(value);

    value = parse("-42");
    EV_CHECK_INT(eventium_json_int(value, 0), -42);
    eventium_json_free(value);

    /* A real fraction stays a double and is not silently truncated. */
    value = parse("1.5");
    EV_CHECK(eventium_json_number(value, 0.0) > 1.49 &&
             eventium_json_number(value, 0.0) < 1.51);
    eventium_json_free(value);

    value = parse("2.0e3");
    EV_CHECK(eventium_json_number(value, 0.0) > 1999.0 &&
             eventium_json_number(value, 0.0) < 2001.0);
    eventium_json_free(value);
}

static void test_objects_and_arrays(void)
{
    eventium_json_t *value = parse(
        "{\"a\":1,\"b\":[true,null,\"x\"],\"c\":{\"d\":\"deep\"}}");
    EV_CHECK_INT(eventium_json_object_size(value), 3);
    EV_CHECK_INT(eventium_json_int(eventium_json_get(value, "a"), 0), 1);

    const eventium_json_t *array = eventium_json_get(value, "b");
    EV_CHECK_INT(eventium_json_array_length(array), 3);
    EV_CHECK(eventium_json_bool(eventium_json_at(array, 0), false));
    EV_CHECK_INT(eventium_json_type_of(eventium_json_at(array, 1)),
                 EVENTIUM_JSON_NULL);
    EV_CHECK_STR(eventium_json_string(eventium_json_at(array, 2), NULL), "x");
    EV_CHECK(eventium_json_at(array, 3) == NULL);

    /* Four nested NULL checks at every call site is where C clients crash. */
    EV_CHECK_STR(eventium_json_string(eventium_json_path(value, "c.d"), NULL), "deep");
    EV_CHECK(eventium_json_path(value, "c.missing.deeper") == NULL);
    EV_CHECK(eventium_json_path(value, "b.0") != NULL);

    EV_CHECK_STR(eventium_json_key_at(value, 0), "a");
    EV_CHECK(eventium_json_value_at(value, 2) != NULL);
    EV_CHECK(eventium_json_key_at(value, 9) == NULL);
    eventium_json_free(value);
}

static void test_escapes_and_unicode(void)
{
    eventium_json_t *value = parse("\"a\\\"b\\\\c\\nd\\te\"");
    EV_CHECK_STR(eventium_json_string(value, NULL), "a\"b\\c\nd\te");
    eventium_json_free(value);

    /* A surrogate pair is one code point, not two broken halves. */
    value = parse("\"\\uD83D\\uDE00\"");
    const char *emoji = eventium_json_string(value, "");
    EV_CHECK_INT(strlen(emoji), 4);
    EV_CHECK_INT((unsigned char)emoji[0], 0xF0);
    eventium_json_free(value);

    /* A lone surrogate is not valid UTF-8; U+FFFD is the honest rendering. */
    value = parse("\"\\uD83D\"");
    EV_CHECK_STR(eventium_json_string(value, NULL), "\xEF\xBF\xBD");
    eventium_json_free(value);

    value = parse("\"caf\\u00e9\"");
    EV_CHECK_STR(eventium_json_string(value, NULL), "caf\xC3\xA9");
    eventium_json_free(value);
}

static void test_round_trip(void)
{
    const char *source = "{\"n\":null,\"t\":true,\"i\":7,\"s\":\"a\\nb\",\"a\":[1,2]}";
    eventium_json_t *value = parse(source);
    char *text = NULL;
    EV_CHECK_INT(eventium_json_write(value, &text, NULL), EVENTIUM_OK);
    EV_CHECK_STR(text, source);
    eventium_string_free(text);
    eventium_json_free(value);
}

static void test_depth_cap(void)
{
    /*
     * A parser without a depth cap turns a deeply nested response into a
     * stack overflow -- a crash triggered by something the server sent.
     */
    char deep[4096];
    size_t at = 0;
    for (size_t i = 0; i < 200; i++) {
        deep[at++] = '[';
    }
    for (size_t i = 0; i < 200; i++) {
        deep[at++] = ']';
    }
    deep[at] = '\0';
    expect_refused(deep, "deeper than EV_JSON_MAX_DEPTH");

    /* Just inside the cap still parses. */
    at = 0;
    for (size_t i = 0; i < EV_JSON_MAX_DEPTH - 1; i++) {
        deep[at++] = '[';
    }
    for (size_t i = 0; i < EV_JSON_MAX_DEPTH - 1; i++) {
        deep[at++] = ']';
    }
    deep[at] = '\0';
    eventium_json_t *value = parse(deep);
    EV_CHECK(value != NULL);
    eventium_json_free(value);
}

static void test_malformed_is_refused(void)
{
    expect_refused("", "empty input");
    expect_refused("{", "unterminated object");
    expect_refused("[1,", "unterminated array");
    expect_refused("{\"a\" 1}", "missing colon");
    expect_refused("{\"a\":1,}", "trailing comma");
    expect_refused("\"unterminated", "unterminated string");
    expect_refused("tru", "truncated literal");
    /*
     * strtod accepts every one of these; JSON does not. A client that takes
     * them disagrees with the server about what a document means.
     */
    expect_refused("01", "leading zero");
    expect_refused("-01", "leading zero after a sign");
    expect_refused("1.", "fraction with no digits");
    expect_refused(".5", "no integer part");
    expect_refused("1e", "exponent with no digits");
    expect_refused("1e+", "exponent with a sign and no digits");
    expect_refused("0x10", "hexadecimal");
    expect_refused("Infinity", "not JSON");
    expect_refused("-", "sign alone");
    expect_refused("{\"a\":1} trailing", "trailing content");
    expect_refused("NaN", "not JSON");
    expect_refused("'single'", "single quotes");
}

static void test_length_argument(void)
{
    /* An explicit length means a body need not be NUL-terminated. */
    const char *text = "{\"a\":1}garbage";
    eventium_json_t *value = NULL;
    EV_CHECK_INT(eventium_json_parse(text, 7, &value, NULL), EVENTIUM_OK);
    EV_CHECK_INT(eventium_json_int(eventium_json_get(value, "a"), 0), 1);
    eventium_json_free(value);
}

static void test_page_items(void)
{
    /*
     * The deployed gateway is not uniform about the collection key. Trying
     * each known one is honest about that; picking one and getting it wrong
     * reports an empty page from a non-empty response.
     */
    static const char *const shapes[] = {
        "{\"items\":[1,2,3]}",
        "{\"data\":[1,2,3]}",
        "{\"results\":[1,2,3]}",
        "{\"threads\":[1,2,3]}",
        "{\"endpoints\":[1,2,3]}",
        "{\"events\":[1,2,3]}",
        "{\"deliveries\":[1,2,3]}",
        "{\"tools\":[1,2,3]}",
        "{\"skills\":[1,2,3]}",
        "{\"listings\":[1,2,3]}",
        "{\"scopes\":[1,2,3]}",
        /* GET /api/api-keys really does use "keys"; it was missing from the
         * list in all four SDKs. */
        "{\"keys\":[1,2,3]}",
    };
    for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        eventium_json_t *page = parse(shapes[i]);
        const eventium_json_t *items = eventium_json_page_items(page);
        EV_CHECK_MSG(items != NULL && eventium_json_array_length(items) == 3,
                     "no collection found in %s", shapes[i]);
        eventium_json_free(page);
    }

    /* A bare array IS the page. */
    eventium_json_t *bare = parse("[1,2]");
    EV_CHECK_INT(eventium_json_array_length(eventium_json_page_items(bare)), 2);
    eventium_json_free(bare);

    eventium_json_t *none = parse("{\"total\":0}");
    EV_CHECK(eventium_json_page_items(none) == NULL);
    eventium_json_free(none);
}

static void test_accessors_are_null_safe(void)
{
    /* Every accessor takes NULL, because an absent member returns NULL and a
     * caller will chain straight into the next call. */
    EV_CHECK(eventium_json_get(NULL, "a") == NULL);
    EV_CHECK(eventium_json_path(NULL, "a.b") == NULL);
    EV_CHECK_STR(eventium_json_string(NULL, "d"), "d");
    EV_CHECK_INT(eventium_json_int(NULL, 5), 5);
    EV_CHECK(eventium_json_bool(NULL, true));
    EV_CHECK_INT(eventium_json_array_length(NULL), 0);
    EV_CHECK(eventium_json_at(NULL, 0) == NULL);
    EV_CHECK_INT(eventium_json_object_size(NULL), 0);
    EV_CHECK(eventium_json_key_at(NULL, 0) == NULL);
    EV_CHECK(eventium_json_value_at(NULL, 0) == NULL);
    EV_CHECK(eventium_json_page_items(NULL) == NULL);
    EV_CHECK_INT(eventium_json_type_of(NULL), EVENTIUM_JSON_NULL);
    eventium_json_free(NULL);
}

static const ev_test_case cases[] = {
    {"scalars", test_scalars},
    {"integers stay exact", test_integers_stay_exact},
    {"objects and arrays", test_objects_and_arrays},
    {"escapes and unicode", test_escapes_and_unicode},
    {"round trip", test_round_trip},
    {"depth cap", test_depth_cap},
    {"malformed is refused", test_malformed_is_refused},
    {"explicit length", test_length_argument},
    {"page items", test_page_items},
    {"accessors are null safe", test_accessors_are_null_safe},
};

EV_TEST_MAIN(cases)
