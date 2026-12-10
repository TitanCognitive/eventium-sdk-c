/*
 * The SDK's surface against the embedded contract.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * These are the tests that make the support matrix enforceable rather than
 * decorative: a path table typo, a stale contract version, or a collection
 * key the gateway returns and this SDK does not look for all fail here.
 *
 * The last of those is SDK-DEFECT-01. `GET /api/api-keys` returns its
 * collection under "keys", no SDK looked there, and `api_keys.list()`
 * returned an empty list from a good response. Four test suites were green
 * on it, because the fixture for that endpoint had been written to match the
 * code instead of the contract.
 *
 * So the guard below does not assert a list. It DERIVES the required keys
 * from the embedded document and asserts the page reader finds every one.
 * A hand-kept list is the thing that failed; asserting one would re-enact
 * the defect in test form.
 */

#include "harness.h"
#include "internal.h"

#define EV_MAX_COLLECTION_KEYS 64
#define EV_MAX_KEY_LENGTH 64
#define EV_MAX_REF_DEPTH 8

/* ------------------------------------------------------------- utilities */

static eventium_json_t *parse_contract(void)
{
    eventium_json_t *document = NULL;
    eventium_error_t *error = NULL;
    eventium_status status =
        eventium_json_parse(ev_contract_json, SIZE_MAX, &document, &error);
    if (status != EVENTIUM_OK) {
        EV_FAIL("the embedded contract does not parse: %s",
                eventium_error_message(error));
        eventium_error_free(error);
        return NULL;
    }
    return document;
}

/**
 * Follow a local `$ref` to the schema it names.
 *
 * Depth-bounded: a `$ref` cycle in the document must make this give up and
 * fail a test, not recurse until the stack dies. A test that crashes the
 * runner tells you less than one that fails.
 */
static const eventium_json_t *resolve_schema(const eventium_json_t *schemas,
                                             const eventium_json_t *schema,
                                             int depth)
{
    static const char prefix[] = "#/components/schemas/";

    if (!schema || depth > EV_MAX_REF_DEPTH) {
        return NULL;
    }
    const char *reference = eventium_json_string(eventium_json_get(schema, "$ref"), NULL);
    if (reference && strncmp(reference, prefix, sizeof(prefix) - 1) == 0) {
        const eventium_json_t *target =
            eventium_json_get(schemas, reference + (sizeof(prefix) - 1));
        return resolve_schema(schemas, target, depth + 1);
    }
    return schema;
}

/** A tiny set, because the same key appears under several operations. */
typedef struct {
    char names[EV_MAX_COLLECTION_KEYS][EV_MAX_KEY_LENGTH];
    size_t count;
    bool overflowed;
} ev_key_set;

static void key_set_add(ev_key_set *set, const char *name)
{
    if (!name || !*name) {
        return;
    }
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->names[i], name) == 0) {
            return;
        }
    }
    if (set->count >= EV_MAX_COLLECTION_KEYS || strlen(name) >= EV_MAX_KEY_LENGTH) {
        /* Recorded rather than silently dropped: a truncated derivation would
         * make the guard below pass by having required less. */
        set->overflowed = true;
        return;
    }
    snprintf(set->names[set->count], EV_MAX_KEY_LENGTH, "%s", name);
    set->count++;
}

/**
 * Every array-valued property of a 2xx response in the embedded contract.
 *
 * This is the whole point of the file: the required set is read out of the
 * document, so a key the gateway starts returning cannot be missed by a
 * maintainer forgetting to add it somewhere.
 */
static void collect_contract_collection_keys(const eventium_json_t *document,
                                             ev_key_set *set)
{
    const eventium_json_t *schemas = eventium_json_path(document, "components.schemas");
    const eventium_json_t *paths = eventium_json_get(document, "paths");
    if (!paths) {
        return;
    }

    for (size_t p = 0; p < eventium_json_object_size(paths); p++) {
        const eventium_json_t *operations = eventium_json_value_at(paths, p);
        if (eventium_json_type_of(operations) != EVENTIUM_JSON_OBJECT) {
            continue;
        }
        for (size_t o = 0; o < eventium_json_object_size(operations); o++) {
            const eventium_json_t *operation = eventium_json_value_at(operations, o);
            const eventium_json_t *responses = eventium_json_get(operation, "responses");
            /* A path item also holds non-operation members such as
             * "parameters"; only the ones carrying responses are operations. */
            if (eventium_json_type_of(responses) != EVENTIUM_JSON_OBJECT) {
                continue;
            }
            for (size_t r = 0; r < eventium_json_object_size(responses); r++) {
                const char *status = eventium_json_key_at(responses, r);
                if (!status || status[0] != '2') {
                    continue;
                }
                const eventium_json_t *content =
                    eventium_json_get(eventium_json_value_at(responses, r), "content");
                if (eventium_json_type_of(content) != EVENTIUM_JSON_OBJECT) {
                    continue;
                }
                for (size_t m = 0; m < eventium_json_object_size(content); m++) {
                    const eventium_json_t *media = eventium_json_value_at(content, m);
                    const eventium_json_t *schema = resolve_schema(
                        schemas, eventium_json_get(media, "schema"), 0);
                    const eventium_json_t *properties =
                        eventium_json_get(schema, "properties");
                    if (eventium_json_type_of(properties) != EVENTIUM_JSON_OBJECT) {
                        continue;
                    }
                    for (size_t i = 0; i < eventium_json_object_size(properties); i++) {
                        const eventium_json_t *property = resolve_schema(
                            schemas, eventium_json_value_at(properties, i), 0);
                        const char *type =
                            eventium_json_string(eventium_json_get(property, "type"), "");
                        if (strcmp(type, "array") == 0) {
                            key_set_add(set, eventium_json_key_at(properties, i));
                        }
                    }
                }
            }
        }
    }
}

/** Whether `eventium_json_page_items` finds a collection under `name`. */
static bool page_reader_recognises(const char *name)
{
    char text[EV_MAX_KEY_LENGTH + 32];
    int written = snprintf(text, sizeof(text), "{\"%s\":[{\"id\":\"x\"}]}", name);
    if (written <= 0 || (size_t)written >= sizeof(text)) {
        EV_FAIL("could not build a page fixture for %s", name);
        return false;
    }

    eventium_json_t *page = NULL;
    eventium_error_t *error = NULL;
    if (eventium_json_parse(text, SIZE_MAX, &page, &error) != EVENTIUM_OK) {
        EV_FAIL("fixture %s does not parse: %s", text, eventium_error_message(error));
        eventium_error_free(error);
        return false;
    }
    const eventium_json_t *items = eventium_json_page_items(page);
    bool found = items != NULL && eventium_json_array_length(items) == 1;
    eventium_json_free(page);
    return found;
}

/* ------------------------------------------------------------ the pinning */

static void test_the_embedded_contract_is_the_document_we_think_it_is(void)
{
    eventium_json_t *document = parse_contract();
    if (!document) {
        return;
    }
    const char *version =
        eventium_json_string(eventium_json_path(document, "info.version"), "");

    /* Three statements of the same version that are produced separately: the
     * document itself, the generated constant, and the public accessor. A
     * regenerated contract that did not update the constant shows up here. */
    EV_CHECK_STR(version, ev_contract_version_string);
    EV_CHECK_STR(eventium_contract_version(), ev_contract_version_string);
    EV_CHECK_STR(eventium_contract_json(), ev_contract_json);

    /* Compared against the GENERATED count, not a literal. The literal form
     * of this check shipped in v0.1.4 asserting 34 against a document
     * publishing 37, so the released artifact failed its own suite while the
     * three version statements above it were all correct. A number a human
     * maintains beside three that are generated is the one that goes stale. */
    EV_CHECK(ev_contract_path_count > 0);
    EV_CHECK(eventium_json_object_size(eventium_json_get(document, "paths"))
             == ev_contract_path_count);
    eventium_json_free(document);
}

static void test_every_path_this_sdk_calls_is_published(void)
{
    eventium_json_t *document = parse_contract();
    if (!document) {
        return;
    }
    const eventium_json_t *paths = eventium_json_get(document, "paths");

    /* A path table entry that is not in the contract is a path this SDK would
     * call and the gateway would answer 405 for. A typo cannot reach a
     * release. */
    EV_CHECK(ev_path_count > 0);
    for (size_t i = 0; i < ev_path_count; i++) {
        EV_CHECK_MSG(eventium_json_get(paths, ev_paths[i].path) != NULL,
                     "%s -> \"%s\" is not in the published contract",
                     ev_paths[i].name, ev_paths[i].path);
    }
    eventium_json_free(document);
}

static void test_the_path_table_has_no_duplicate_name(void)
{
    for (size_t i = 0; i < ev_path_count; i++) {
        for (size_t j = i + 1; j < ev_path_count; j++) {
            EV_CHECK_MSG(strcmp(ev_paths[i].name, ev_paths[j].name) != 0,
                         "two entries are both named \"%s\"; ev_path() would "
                         "return whichever comes first",
                         ev_paths[i].name);
        }
    }
}

/* -------------------------------------------------------- SDK-DEFECT-01 */

static void test_the_derivation_still_finds_collections(void)
{
    /* Guards the guard. If the walk above stops matching the document's shape
     * -- a restructured contract, a parser change -- it would find nothing to
     * require and the next test would pass while asserting nothing. A guard
     * that silently requires nothing is worse than no guard, because it reads
     * as green. */
    eventium_json_t *document = parse_contract();
    if (!document) {
        return;
    }
    ev_key_set set = {{{0}}, 0, false};
    collect_contract_collection_keys(document, &set);

    EV_CHECK_MSG(!set.overflowed,
                 "the derivation overflowed its set, so it required less than "
                 "the contract declares");
    EV_CHECK_MSG(set.count >= 5, "only derived %zu collection keys", set.count);

    bool saw_keys = false;
    for (size_t i = 0; i < set.count; i++) {
        if (strcmp(set.names[i], "keys") == 0) {
            saw_keys = true;
        }
    }
    EV_CHECK_MSG(saw_keys,
                 "\"keys\" is not in the derived set, so the test below could "
                 "not catch SDK-DEFECT-01 even with the defect present");
    eventium_json_free(document);
}

static void test_every_contract_collection_key_is_recognised(void)
{
    eventium_json_t *document = parse_contract();
    if (!document) {
        return;
    }
    ev_key_set set = {{{0}}, 0, false};
    collect_contract_collection_keys(document, &set);

    for (size_t i = 0; i < set.count; i++) {
        EV_CHECK_MSG(page_reader_recognises(set.names[i]),
                     "the contract returns \"%s\" but eventium_json_page_items "
                     "does not look there, so that operation reports an empty "
                     "page from a successful response (this is SDK-DEFECT-01, "
                     "which was exactly \"keys\")",
                     set.names[i]);
    }
    eventium_json_free(document);
}

static void test_the_api_keys_collection_is_read(void)
{
    /* The specific regression. GET /api/api-keys returns {"keys": [...]}. */
    eventium_json_t *page = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK(eventium_json_parse("{\"keys\":[{\"id\":\"k1\"},{\"id\":\"k2\"}]}",
                                 SIZE_MAX, &page, &error) == EVENTIUM_OK);
    const eventium_json_t *items = eventium_json_page_items(page);
    EV_CHECK(items != NULL);
    EV_CHECK_INT(eventium_json_array_length(items), 2);
    EV_CHECK_STR(eventium_json_string(eventium_json_path(items, "0.id"), ""), "k1");
    EV_CHECK_STR(eventium_json_string(eventium_json_path(items, "1.id"), ""), "k2");
    eventium_json_free(page);
    eventium_error_free(error);
}

static void test_a_non_array_keys_is_not_a_collection(void)
{
    /* "keys" is an ordinary English word. A scalar or object under it is not
     * a page and must not be coerced into one. */
    static const char *const not_pages[] = {
        "{\"keys\":7}",
        "{\"keys\":\"k1\"}",
        "{\"keys\":{\"a\":1}}",
        "{\"keys\":null}",
        "{\"meta\":{\"total\":0}}",
    };
    for (size_t i = 0; i < sizeof(not_pages) / sizeof(not_pages[0]); i++) {
        eventium_json_t *page = NULL;
        eventium_error_t *error = NULL;
        if (eventium_json_parse(not_pages[i], SIZE_MAX, &page, &error) != EVENTIUM_OK) {
            EV_FAIL("fixture %s does not parse", not_pages[i]);
            eventium_error_free(error);
            continue;
        }
        EV_CHECK_MSG(eventium_json_page_items(page) == NULL,
                     "%s was read as a page", not_pages[i]);
        eventium_json_free(page);
    }
}

static void test_an_empty_collection_is_empty_not_absent(void)
{
    /* An account with no keys and an unreadable response must not look alike
     * to a caller: the first is an array of length 0, not NULL. */
    eventium_json_t *page = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK(eventium_json_parse("{\"keys\":[]}", SIZE_MAX, &page, &error) == EVENTIUM_OK);
    const eventium_json_t *items = eventium_json_page_items(page);
    EV_CHECK(items != NULL);
    EV_CHECK_INT(eventium_json_array_length(items), 0);
    eventium_json_free(page);
    eventium_error_free(error);
}

static void test_keys_has_the_lowest_precedence(void)
{
    /* Appended, not inserted: a response carrying both resolves as it did
     * before this key existed. Precedence is observable behaviour, so moving
     * it would be a silent change to what an existing caller receives. */
    eventium_json_t *page = NULL;
    eventium_error_t *error = NULL;
    EV_CHECK(eventium_json_parse("{\"items\":[{\"id\":\"first\"}],"
                                 "\"keys\":[{\"id\":\"second\"},{\"id\":\"third\"}]}",
                                 SIZE_MAX, &page, &error) == EVENTIUM_OK);
    const eventium_json_t *items = eventium_json_page_items(page);
    EV_CHECK_INT(eventium_json_array_length(items), 1);
    EV_CHECK_STR(eventium_json_string(eventium_json_path(items, "0.id"), ""), "first");
    eventium_json_free(page);
    eventium_error_free(error);
}

/* The three version numbers this package states about ITSELF.
 *
 * v0.1.4 shipped with all three disagreeing: the git tag said 0.1.4, the
 * newest changelog entry said 0.1.3, and EVENTIUM_VERSION_STRING said 0.1.0 --
 * so every consumer sent `User-Agent: libeventium/0.1.0` whatever they built,
 * and the public accessor confirmed the wrong value. Nothing in tests/ or
 * CMakeLists.txt mentioned either name, so there was no guard at all.
 *
 * HONEST LIMIT, stated so nobody reads more into a green run than it carries:
 * this catches a PARTIAL bump -- the numeric macros moved and the string did
 * not, or the linked library disagrees with the headers it was built from. It
 * cannot catch "nobody bumped anything", because the git tag and CHANGELOG.md
 * are outside the translation unit and this library deliberately reads no
 * files. Closing that needs the build to pass a source directory in; filed in
 * CHANGELOG.md as a follow-up rather than left implicit. */
static void test_the_version_the_package_states_about_itself_is_consistent(void)
{
    char composed[32];
    int written = snprintf(composed, sizeof composed, "%d.%d.%d",
                           EVENTIUM_VERSION_MAJOR, EVENTIUM_VERSION_MINOR,
                           EVENTIUM_VERSION_PATCH);
    EV_CHECK(written > 0 && (size_t)written < sizeof composed);
    EV_CHECK_STR(composed, EVENTIUM_VERSION_STRING);

    /* The library actually linked, which is a separate statement from the
     * header macros and is what `eventium_version()` reports to a caller. */
    EV_CHECK_STR(eventium_version(), EVENTIUM_VERSION_STRING);
}

static const ev_test_case cases[] = {
    {"the version the package states about itself is consistent",
     test_the_version_the_package_states_about_itself_is_consistent},
    {"the embedded contract is the document we think it is",
     test_the_embedded_contract_is_the_document_we_think_it_is},
    {"every path this SDK calls is published",
     test_every_path_this_sdk_calls_is_published},
    {"the path table has no duplicate name", test_the_path_table_has_no_duplicate_name},
    {"the derivation still finds collections",
     test_the_derivation_still_finds_collections},
    {"every contract collection key is recognised",
     test_every_contract_collection_key_is_recognised},
    {"the api-keys collection is read", test_the_api_keys_collection_is_read},
    {"a non-array keys is not a collection", test_a_non_array_keys_is_not_a_collection},
    {"an empty collection is empty, not absent",
     test_an_empty_collection_is_empty_not_absent},
    {"keys has the lowest precedence", test_keys_has_the_lowest_precedence},
};

EV_TEST_MAIN(cases)
