/*
 * JSON reading, writing and access.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Hand-written rather than vendored because a C SDK that pulls in a JSON
 * library forces that choice on every consumer, and the shapes this contract
 * uses are small and well known. The trade is that correctness here is this
 * library's responsibility, so the parser is bounded and its tests are the
 * largest suite in the project.
 */

#include "internal.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>

/* ----------------------------------------------------------- allocation */

eventium_json_t *ev_json_new(eventium_json_type type)
{
    eventium_json_t *value = (eventium_json_t *)calloc(1, sizeof(*value));
    if (value) {
        value->type = type;
    }
    return value;
}

eventium_json_t *ev_json_new_string(const char *text)
{
    eventium_json_t *value = ev_json_new(EVENTIUM_JSON_STRING);
    if (!value) {
        return NULL;
    }
    value->as.string = ev_strdup(text ? text : "");
    if (!value->as.string) {
        free(value);
        return NULL;
    }
    return value;
}

eventium_json_t *ev_json_new_bool(bool boolean)
{
    eventium_json_t *value = ev_json_new(EVENTIUM_JSON_BOOL);
    if (value) {
        value->as.boolean = boolean;
    }
    return value;
}

void eventium_json_free(eventium_json_t *value)
{
    if (!value) {
        return;
    }
    switch (value->type) {
    case EVENTIUM_JSON_STRING:
        free(value->as.string);
        break;
    case EVENTIUM_JSON_ARRAY:
        for (size_t i = 0; i < value->as.array.len; i++) {
            eventium_json_free(value->as.array.items[i]);
        }
        free(value->as.array.items);
        break;
    case EVENTIUM_JSON_OBJECT:
        for (size_t i = 0; i < value->as.object.len; i++) {
            free(value->as.object.members[i].key);
            eventium_json_free(value->as.object.members[i].value);
        }
        free(value->as.object.members);
        break;
    default:
        break;
    }
    free(value);
}

int ev_json_array_push(eventium_json_t *array, eventium_json_t *item)
{
    if (!array || array->type != EVENTIUM_JSON_ARRAY || !item) {
        return -1;
    }
    if (array->as.array.len == array->as.array.cap) {
        size_t cap = array->as.array.cap ? array->as.array.cap * 2 : 8;
        eventium_json_t **grown = (eventium_json_t **)realloc(
            array->as.array.items, cap * sizeof(*grown));
        if (!grown) {
            return -1;
        }
        array->as.array.items = grown;
        array->as.array.cap = cap;
    }
    array->as.array.items[array->as.array.len++] = item;
    return 0;
}

int ev_json_object_set(eventium_json_t *object, const char *key, eventium_json_t *value)
{
    if (!object || object->type != EVENTIUM_JSON_OBJECT || !key || !value) {
        return -1;
    }
    if (object->as.object.len == object->as.object.cap) {
        size_t cap = object->as.object.cap ? object->as.object.cap * 2 : 8;
        struct ev_json_member *grown = (struct ev_json_member *)realloc(
            object->as.object.members, cap * sizeof(*grown));
        if (!grown) {
            return -1;
        }
        object->as.object.members = grown;
        object->as.object.cap = cap;
    }
    char *copy = ev_strdup(key);
    if (!copy) {
        return -1;
    }
    object->as.object.members[object->as.object.len].key = copy;
    object->as.object.members[object->as.object.len].value = value;
    object->as.object.len++;
    return 0;
}

/* -------------------------------------------------------------- parsing */

typedef struct {
    const char *text;
    size_t len;
    size_t pos;
    const char *failure;   /* set once; the first failure is the useful one */
    size_t failure_pos;
} ev_parser;

static void ev_parse_fail(ev_parser *parser, const char *reason)
{
    if (!parser->failure) {
        parser->failure = reason;
        parser->failure_pos = parser->pos;
    }
}

static void ev_skip_ws(ev_parser *parser)
{
    while (parser->pos < parser->len) {
        char c = parser->text[parser->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            parser->pos++;
        } else {
            break;
        }
    }
}

static eventium_json_t *ev_parse_value(ev_parser *parser, int depth);

/** Append one code point as UTF-8. */
static int ev_append_utf8(ev_buf *out, unsigned long cp)
{
    if (cp <= 0x7F) {
        return ev_buf_append_char(out, (char)cp);
    }
    if (cp <= 0x7FF) {
        char bytes[2] = {(char)(0xC0 | (cp >> 6)), (char)(0x80 | (cp & 0x3F))};
        return ev_buf_append(out, bytes, 2);
    }
    if (cp <= 0xFFFF) {
        char bytes[3] = {(char)(0xE0 | (cp >> 12)), (char)(0x80 | ((cp >> 6) & 0x3F)),
                         (char)(0x80 | (cp & 0x3F))};
        return ev_buf_append(out, bytes, 3);
    }
    char bytes[4] = {(char)(0xF0 | (cp >> 18)), (char)(0x80 | ((cp >> 12) & 0x3F)),
                     (char)(0x80 | ((cp >> 6) & 0x3F)), (char)(0x80 | (cp & 0x3F))};
    return ev_buf_append(out, bytes, 4);
}

static int ev_parse_hex4(ev_parser *parser, unsigned long *out)
{
    if (parser->pos + 4 > parser->len) {
        return -1;
    }
    unsigned long value = 0;
    for (size_t i = 0; i < 4; i++) {
        char c = parser->text[parser->pos + i];
        value <<= 4;
        if (c >= '0' && c <= '9') {
            value |= (unsigned long)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            value |= (unsigned long)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            value |= (unsigned long)(c - 'A' + 10);
        } else {
            return -1;
        }
    }
    parser->pos += 4;
    *out = value;
    return 0;
}

static char *ev_parse_string_raw(ev_parser *parser)
{
    if (parser->pos >= parser->len || parser->text[parser->pos] != '"') {
        ev_parse_fail(parser, "expected a string");
        return NULL;
    }
    parser->pos++;
    ev_buf out;
    ev_buf_init(&out);
    while (1) {
        if (parser->pos >= parser->len) {
            ev_parse_fail(parser, "unterminated string");
            ev_buf_reset(&out);
            return NULL;
        }
        unsigned char c = (unsigned char)parser->text[parser->pos++];
        if (c == '"') {
            return ev_buf_release(&out);
        }
        if (c != '\\') {
            if (c < 0x20) {
                ev_parse_fail(parser, "unescaped control character in string");
                ev_buf_reset(&out);
                return NULL;
            }
            if (ev_buf_append_char(&out, (char)c) != 0) {
                ev_buf_reset(&out);
                return NULL;
            }
            continue;
        }
        if (parser->pos >= parser->len) {
            ev_parse_fail(parser, "unterminated escape");
            ev_buf_reset(&out);
            return NULL;
        }
        char escape = parser->text[parser->pos++];
        int rc = 0;
        switch (escape) {
        case '"':  rc = ev_buf_append_char(&out, '"'); break;
        case '\\': rc = ev_buf_append_char(&out, '\\'); break;
        case '/':  rc = ev_buf_append_char(&out, '/'); break;
        case 'b':  rc = ev_buf_append_char(&out, '\b'); break;
        case 'f':  rc = ev_buf_append_char(&out, '\f'); break;
        case 'n':  rc = ev_buf_append_char(&out, '\n'); break;
        case 'r':  rc = ev_buf_append_char(&out, '\r'); break;
        case 't':  rc = ev_buf_append_char(&out, '\t'); break;
        case 'u': {
            unsigned long cp = 0;
            if (ev_parse_hex4(parser, &cp) != 0) {
                ev_parse_fail(parser, "invalid \\u escape");
                ev_buf_reset(&out);
                return NULL;
            }
            /* Combine a surrogate pair when the low half follows; a lone
             * surrogate is emitted as U+FFFD rather than failing the whole
             * response over one character. */
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (parser->pos + 1 < parser->len && parser->text[parser->pos] == '\\' &&
                    parser->text[parser->pos + 1] == 'u') {
                    size_t save = parser->pos;
                    parser->pos += 2;
                    unsigned long low = 0;
                    if (ev_parse_hex4(parser, &low) == 0 && low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else {
                        parser->pos = save;
                        cp = 0xFFFD;
                    }
                } else {
                    cp = 0xFFFD;
                }
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                cp = 0xFFFD;
            }
            rc = ev_append_utf8(&out, cp);
            break;
        }
        default:
            ev_parse_fail(parser, "invalid escape sequence");
            ev_buf_reset(&out);
            return NULL;
        }
        if (rc != 0) {
            ev_buf_reset(&out);
            return NULL;
        }
    }
}

static bool ev_is_digit(char c)
{
    return c >= '0' && c <= '9';
}

/** Whether the parser is positioned on a digit. */
static bool ev_at_digit(const ev_parser *parser)
{
    return parser->pos < parser->len && ev_is_digit(parser->text[parser->pos]);
}

static eventium_json_t *ev_parse_number(ev_parser *parser)
{
    size_t start = parser->pos;
    bool integral = true;

    if (parser->pos < parser->len && parser->text[parser->pos] == '-') {
        parser->pos++;
    }

    /*
     * The JSON number grammar is enforced here rather than left to strtod,
     * which accepts "01", "0x10", ".5", "1." and "inf" -- none of which are
     * JSON. A client that accepts them disagrees with the server about what a
     * document means, and the disagreement surfaces much later as a value
     * that is subtly not the one that was sent.
     */
    if (!ev_at_digit(parser)) {
        ev_parse_fail(parser, "a number needs at least one digit");
        return NULL;
    }
    if (parser->text[parser->pos] == '0') {
        parser->pos++;
        if (ev_at_digit(parser)) {
            ev_parse_fail(parser, "a leading zero is not valid JSON");
            return NULL;
        }
    } else {
        while (ev_at_digit(parser)) {
            parser->pos++;
        }
    }

    if (parser->pos < parser->len && parser->text[parser->pos] == '.') {
        integral = false;
        parser->pos++;
        if (!ev_at_digit(parser)) {
            ev_parse_fail(parser, "a fraction needs at least one digit");
            return NULL;
        }
        while (ev_at_digit(parser)) {
            parser->pos++;
        }
    }

    if (parser->pos < parser->len &&
        (parser->text[parser->pos] == 'e' || parser->text[parser->pos] == 'E')) {
        integral = false;
        parser->pos++;
        if (parser->pos < parser->len &&
            (parser->text[parser->pos] == '+' || parser->text[parser->pos] == '-')) {
            parser->pos++;
        }
        if (!ev_at_digit(parser)) {
            ev_parse_fail(parser, "an exponent needs at least one digit");
            return NULL;
        }
        while (ev_at_digit(parser)) {
            parser->pos++;
        }
    }
    char *text = ev_strndup(parser->text + start, parser->pos - start);
    if (!text) {
        return NULL;
    }
    eventium_json_t *value = ev_json_new(EVENTIUM_JSON_NUMBER);
    if (!value) {
        free(text);
        return NULL;
    }
    errno = 0;
    char *end = NULL;
    if (integral) {
        long long parsed = strtoll(text, &end, 10);
        if (errno == 0 && end && *end == '\0') {
            value->number_is_integral = true;
            value->integral = (int64_t)parsed;
            value->as.number = (double)parsed;
            free(text);
            return value;
        }
        /* Beyond int64 range: keep it as a double rather than fail. */
        errno = 0;
    }
    value->as.number = strtod(text, &end);
    if (!end || *end != '\0') {
        ev_parse_fail(parser, "invalid number");
        free(text);
        eventium_json_free(value);
        return NULL;
    }
    value->number_is_integral = false;
    free(text);
    return value;
}

static eventium_json_t *ev_parse_object(ev_parser *parser, int depth)
{
    parser->pos++; /* '{' */
    eventium_json_t *object = ev_json_new(EVENTIUM_JSON_OBJECT);
    if (!object) {
        return NULL;
    }
    ev_skip_ws(parser);
    if (parser->pos < parser->len && parser->text[parser->pos] == '}') {
        parser->pos++;
        return object;
    }
    while (1) {
        ev_skip_ws(parser);
        char *key = ev_parse_string_raw(parser);
        if (!key) {
            eventium_json_free(object);
            return NULL;
        }
        ev_skip_ws(parser);
        if (parser->pos >= parser->len || parser->text[parser->pos] != ':') {
            ev_parse_fail(parser, "expected ':'");
            free(key);
            eventium_json_free(object);
            return NULL;
        }
        parser->pos++;
        eventium_json_t *value = ev_parse_value(parser, depth + 1);
        if (!value) {
            free(key);
            eventium_json_free(object);
            return NULL;
        }
        if (ev_json_object_set(object, key, value) != 0) {
            free(key);
            eventium_json_free(value);
            eventium_json_free(object);
            return NULL;
        }
        free(key);
        ev_skip_ws(parser);
        if (parser->pos >= parser->len) {
            ev_parse_fail(parser, "expected ',' or '}'");
            eventium_json_free(object);
            return NULL;
        }
        char c = parser->text[parser->pos];
        if (c == ',') {
            parser->pos++;
            continue;
        }
        if (c == '}') {
            parser->pos++;
            return object;
        }
        ev_parse_fail(parser, "expected ',' or '}'");
        eventium_json_free(object);
        return NULL;
    }
}

static eventium_json_t *ev_parse_array(ev_parser *parser, int depth)
{
    parser->pos++; /* '[' */
    eventium_json_t *array = ev_json_new(EVENTIUM_JSON_ARRAY);
    if (!array) {
        return NULL;
    }
    ev_skip_ws(parser);
    if (parser->pos < parser->len && parser->text[parser->pos] == ']') {
        parser->pos++;
        return array;
    }
    while (1) {
        eventium_json_t *item = ev_parse_value(parser, depth + 1);
        if (!item) {
            eventium_json_free(array);
            return NULL;
        }
        if (ev_json_array_push(array, item) != 0) {
            eventium_json_free(item);
            eventium_json_free(array);
            return NULL;
        }
        ev_skip_ws(parser);
        if (parser->pos >= parser->len) {
            ev_parse_fail(parser, "expected ',' or ']'");
            eventium_json_free(array);
            return NULL;
        }
        char c = parser->text[parser->pos];
        if (c == ',') {
            parser->pos++;
            continue;
        }
        if (c == ']') {
            parser->pos++;
            return array;
        }
        ev_parse_fail(parser, "expected ',' or ']'");
        eventium_json_free(array);
        return NULL;
    }
}

static int ev_match_literal(ev_parser *parser, const char *literal)
{
    size_t len = strlen(literal);
    if (parser->pos + len > parser->len ||
        memcmp(parser->text + parser->pos, literal, len) != 0) {
        ev_parse_fail(parser, "invalid literal");
        return -1;
    }
    parser->pos += len;
    return 0;
}

static eventium_json_t *ev_parse_value(ev_parser *parser, int depth)
{
    if (depth > EV_JSON_MAX_DEPTH) {
        /* Without this cap, deeply nested input is a stack overflow -- a crash
         * triggered by a response rather than a parse error. */
        ev_parse_fail(parser, "nesting too deep");
        return NULL;
    }
    ev_skip_ws(parser);
    if (parser->pos >= parser->len) {
        ev_parse_fail(parser, "unexpected end of input");
        return NULL;
    }
    char c = parser->text[parser->pos];
    switch (c) {
    case '{':
        return ev_parse_object(parser, depth);
    case '[':
        return ev_parse_array(parser, depth);
    case '"': {
        char *text = ev_parse_string_raw(parser);
        if (!text) {
            return NULL;
        }
        eventium_json_t *value = ev_json_new(EVENTIUM_JSON_STRING);
        if (!value) {
            free(text);
            return NULL;
        }
        value->as.string = text;
        return value;
    }
    case 't':
        return ev_match_literal(parser, "true") == 0 ? ev_json_new_bool(true) : NULL;
    case 'f':
        return ev_match_literal(parser, "false") == 0 ? ev_json_new_bool(false) : NULL;
    case 'n':
        return ev_match_literal(parser, "null") == 0 ? ev_json_new(EVENTIUM_JSON_NULL)
                                                     : NULL;
    default:
        return ev_parse_number(parser);
    }
}

eventium_status eventium_json_parse(const char *text, size_t length,
                                    eventium_json_t **out, eventium_error_t **error)
{
    if (!out) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_json_parse requires an out pointer");
    }
    *out = NULL;
    if (!text) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_json_parse requires text");
    }
    ev_parser parser;
    parser.text = text;
    parser.len = (length == SIZE_MAX) ? strlen(text) : length;
    parser.pos = 0;
    parser.failure = NULL;
    parser.failure_pos = 0;

    eventium_json_t *value = ev_parse_value(&parser, 0);
    if (!value) {
        return ev_failf(error, EVENTIUM_ERR_RESPONSE, "INVALID_JSON",
                        "%s at offset %zu",
                        parser.failure ? parser.failure : "could not parse JSON",
                        parser.failure_pos);
    }
    ev_skip_ws(&parser);
    if (parser.pos != parser.len) {
        eventium_json_free(value);
        return ev_failf(error, EVENTIUM_ERR_RESPONSE, "INVALID_JSON",
                        "trailing content at offset %zu", parser.pos);
    }
    *out = value;
    return EVENTIUM_OK;
}

/* --------------------------------------------------------------- access */

eventium_json_type eventium_json_type_of(const eventium_json_t *value)
{
    return value ? value->type : EVENTIUM_JSON_NULL;
}

const eventium_json_t *eventium_json_get(const eventium_json_t *object, const char *key)
{
    if (!object || object->type != EVENTIUM_JSON_OBJECT || !key) {
        return NULL;
    }
    for (size_t i = 0; i < object->as.object.len; i++) {
        if (strcmp(object->as.object.members[i].key, key) == 0) {
            return object->as.object.members[i].value;
        }
    }
    return NULL;
}

const eventium_json_t *eventium_json_path(const eventium_json_t *value,
                                          const char *dotted_path)
{
    if (!value || !dotted_path) {
        return NULL;
    }
    const eventium_json_t *current = value;
    const char *segment = dotted_path;
    while (*segment) {
        const char *dot = strchr(segment, '.');
        size_t len = dot ? (size_t)(dot - segment) : strlen(segment);
        if (len == 0) {
            return NULL;
        }
        char key[256];
        if (len >= sizeof(key)) {
            return NULL;
        }
        memcpy(key, segment, len);
        key[len] = '\0';
        /*
         * An all-digit segment indexes an array and names a member of an
         * object. The NODE's type decides, so there is no ambiguity when an
         * object genuinely has a key like "0".
         */
        bool numeric = true;
        for (size_t i = 0; i < len; i++) {
            if (key[i] < '0' || key[i] > '9') {
                numeric = false;
                break;
            }
        }
        if (numeric && current->type == EVENTIUM_JSON_ARRAY) {
            current = eventium_json_at(current, strtoul(key, NULL, 10));
        } else {
            current = eventium_json_get(current, key);
        }
        if (!current) {
            return NULL;
        }
        segment = dot ? dot + 1 : segment + len;
    }
    return current;
}

size_t eventium_json_array_length(const eventium_json_t *array)
{
    return (array && array->type == EVENTIUM_JSON_ARRAY) ? array->as.array.len : 0;
}

const eventium_json_t *eventium_json_at(const eventium_json_t *array, size_t index)
{
    if (!array || array->type != EVENTIUM_JSON_ARRAY || index >= array->as.array.len) {
        return NULL;
    }
    return array->as.array.items[index];
}

size_t eventium_json_object_size(const eventium_json_t *object)
{
    return (object && object->type == EVENTIUM_JSON_OBJECT) ? object->as.object.len : 0;
}

const char *eventium_json_key_at(const eventium_json_t *object, size_t index)
{
    if (!object || object->type != EVENTIUM_JSON_OBJECT || index >= object->as.object.len) {
        return NULL;
    }
    return object->as.object.members[index].key;
}

const eventium_json_t *eventium_json_value_at(const eventium_json_t *object, size_t index)
{
    if (!object || object->type != EVENTIUM_JSON_OBJECT || index >= object->as.object.len) {
        return NULL;
    }
    return object->as.object.members[index].value;
}

const char *eventium_json_string(const eventium_json_t *value, const char *fallback)
{
    return (value && value->type == EVENTIUM_JSON_STRING) ? value->as.string : fallback;
}

double eventium_json_number(const eventium_json_t *value, double fallback)
{
    return (value && value->type == EVENTIUM_JSON_NUMBER) ? value->as.number : fallback;
}

int64_t eventium_json_int(const eventium_json_t *value, int64_t fallback)
{
    if (!value || value->type != EVENTIUM_JSON_NUMBER) {
        return fallback;
    }
    if (value->number_is_integral) {
        return value->integral;
    }
    /* A fractional value read as an integer truncates, as C does elsewhere;
     * a NaN or infinity would be undefined behaviour to cast, so guard it. */
    if (!isfinite(value->as.number)) {
        return fallback;
    }
    return (int64_t)value->as.number;
}

bool eventium_json_bool(const eventium_json_t *value, bool fallback)
{
    return (value && value->type == EVENTIUM_JSON_BOOL) ? value->as.boolean : fallback;
}

const eventium_json_t *eventium_json_page_items(const eventium_json_t *page)
{
    if (!page) {
        return NULL;
    }
    if (page->type == EVENTIUM_JSON_ARRAY) {
        return page;
    }
    if (page->type != EVENTIUM_JSON_OBJECT) {
        return NULL;
    }
    /*
     * The contract describes these as pages without naming the collection key
     * for every one, and the deployed gateway is not uniform ("threads" here,
     * "items" there). Trying each known key is honest about that; picking one
     * and getting it wrong would report an empty page from a non-empty
     * response. The order matches the other SDKs' lists exactly.
     */
    static const char *const keys[] = {
        "items", "data", "results", "threads", "scopes", "tools", "skills",
        "endpoints", "deliveries", "events", "listings",
        /*
         * "keys" is the collection name GET /api/api-keys actually uses. It
         * was missing from this list in all four SDKs until test_contract
         * derived the required set from the embedded contract and found it, so
         * api_keys.list() reported an empty page from a non-empty response.
         * Appended rather than inserted, so no existing resolution changes.
         */
        "keys",
        /* api_key_scopes/models added 2026-12-02 with the 37/42 re-pin; appended, never inserted. */
        "api_key_scopes",
        "models",
        /* access_overlays/privileged_grants: GET /api/me/capabilities returns the
         * CapabilityDocumentV1 with both as arrays (2026-12-09.3 re-pin). Appended. */
        "access_overlays",
        "privileged_grants",
        NULL,
    };
    for (size_t i = 0; keys[i]; i++) {
        const eventium_json_t *candidate = eventium_json_get(page, keys[i]);
        if (candidate && candidate->type == EVENTIUM_JSON_ARRAY) {
            return candidate;
        }
    }
    return NULL;
}

/* -------------------------------------------------------------- writing */

static int ev_write_string(const char *text, ev_buf *out)
{
    if (ev_buf_append_char(out, '"') != 0) {
        return -1;
    }
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        unsigned char c = *p;
        int rc;
        switch (c) {
        case '"':  rc = ev_buf_append_str(out, "\\\""); break;
        case '\\': rc = ev_buf_append_str(out, "\\\\"); break;
        case '\n': rc = ev_buf_append_str(out, "\\n"); break;
        case '\r': rc = ev_buf_append_str(out, "\\r"); break;
        case '\t': rc = ev_buf_append_str(out, "\\t"); break;
        case '\b': rc = ev_buf_append_str(out, "\\b"); break;
        case '\f': rc = ev_buf_append_str(out, "\\f"); break;
        default:
            if (c < 0x20) {
                /* An unescaped control character makes a body the gateway
                 * cannot parse. */
                rc = ev_buf_printf(out, "\\u%04x", (unsigned)c);
            } else {
                rc = ev_buf_append_char(out, (char)c);
            }
            break;
        }
        if (rc != 0) {
            return -1;
        }
    }
    return ev_buf_append_char(out, '"');
}

int ev_json_write_buf(const eventium_json_t *value, ev_buf *out, int depth)
{
    if (depth > EV_JSON_MAX_DEPTH) {
        return -1;
    }
    if (!value) {
        return ev_buf_append_str(out, "null");
    }
    switch (value->type) {
    case EVENTIUM_JSON_NULL:
        return ev_buf_append_str(out, "null");
    case EVENTIUM_JSON_BOOL:
        return ev_buf_append_str(out, value->as.boolean ? "true" : "false");
    case EVENTIUM_JSON_NUMBER:
        if (value->number_is_integral) {
            return ev_buf_printf(out, "%" PRId64, value->integral);
        }
        if (!isfinite(value->as.number)) {
            /* JSON has no NaN or Infinity, and emitting the token would
             * produce a body the gateway cannot parse. */
            return -1;
        }
        /* 17 significant digits round-trips an IEEE-754 double exactly. */
        return ev_buf_printf(out, "%.17g", value->as.number);
    case EVENTIUM_JSON_STRING:
        return ev_write_string(value->as.string, out);
    case EVENTIUM_JSON_ARRAY: {
        if (ev_buf_append_char(out, '[') != 0) {
            return -1;
        }
        for (size_t i = 0; i < value->as.array.len; i++) {
            if (i && ev_buf_append_char(out, ',') != 0) {
                return -1;
            }
            if (ev_json_write_buf(value->as.array.items[i], out, depth + 1) != 0) {
                return -1;
            }
        }
        return ev_buf_append_char(out, ']');
    }
    case EVENTIUM_JSON_OBJECT: {
        if (ev_buf_append_char(out, '{') != 0) {
            return -1;
        }
        for (size_t i = 0; i < value->as.object.len; i++) {
            if (i && ev_buf_append_char(out, ',') != 0) {
                return -1;
            }
            if (ev_write_string(value->as.object.members[i].key, out) != 0 ||
                ev_buf_append_char(out, ':') != 0 ||
                ev_json_write_buf(value->as.object.members[i].value, out, depth + 1) != 0) {
                return -1;
            }
        }
        return ev_buf_append_char(out, '}');
    }
    default:
        return -1;
    }
}

eventium_status eventium_json_write(const eventium_json_t *value, char **out,
                                    eventium_error_t **error)
{
    if (!out) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "eventium_json_write requires an out pointer");
    }
    *out = NULL;
    ev_buf buf;
    ev_buf_init(&buf);
    if (ev_json_write_buf(value, &buf, 0) != 0) {
        ev_buf_reset(&buf);
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "UNSERIALISABLE",
                        "the value could not be serialised as JSON");
    }
    *out = ev_buf_release(&buf);
    return *out ? EVENTIUM_OK
                : ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                           "out of memory while serialising JSON");
}
