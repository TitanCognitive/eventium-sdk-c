/*
 * The published operations.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One function per operation in the published developer contract, each a thin
 * wrapper over eventium_send. Written by hand rather than generated: the set
 * is small, the ABI has to stay stable across releases, and a generated
 * surface would have to be regenerated to stay auditable against the
 * contract. A test checks every path in ev_paths against the pinned document.
 *
 * Operations the platform implements but does not publish are absent --
 * notably there is no /projects collection, so eventium_me_scopes is the
 * project-discovery call. See sdk/python/docs/API-SUPPORT-MATRIX.md, which
 * governs every official SDK.
 */

#include "internal.h"

/* ===================================================================== */
/* Path table                                                            */
/* ===================================================================== */

const ev_path_entry ev_paths[] = {
    {"health", "/api/health"},
    {"healthDeps", "/api/health/deps"},
    {"publicConfig", "/api/public-config"},
    /*
     * The two auth_flow paths are listed so the coverage test compares a
     * table identical to the other SDKs', but they have no wrapper here: both
     * are browser cookie flows, and an SDK call that set a __Host- cookie in
     * a C process would have nowhere to keep it.
     */
    {"authSession", "/api/auth/session"},
    {"authLogout", "/api/auth/logout"},
    {"meScopes", "/api/me/scopes"},
    {"meCapabilities", "/api/me/capabilities"},
    {"apiKeys", "/api/api-keys"},
    {"apiKeyItem", "/api/api-keys/{key_id}"},
    {"chatThreads", "/api/chat/threads"},
    {"chatStream", "/api/chat/stream"},
    {"webhookEvents", "/api/webhooks/events"},
    {"webhookEndpoints", "/api/webhooks/endpoints"},
    {"webhookEndpointItem", "/api/webhooks/endpoints/{endpoint_id}"},
    {"webhookDeliveries", "/api/webhooks/deliveries"},
    {"webhookTest", "/api/webhooks/test"},
    {"mcpTools", "/api/mcp/tools"},
    {"mcpToolsInstall", "/api/mcp/tools/install"},
    {"mcpToolsInvoke", "/api/mcp/tools/invoke"},
    {"skills", "/api/skills"},
    {"skillsInstall", "/api/skills/install"},
    {"marketplaceListings", "/api/marketplace/listings"},
    {"marketplaceInstall", "/api/marketplace/listings/{listing_id}/install"},
    {"documentsIngest", "/api/documents/ingest"},
    {"mediaUploadsInit", "/api/media/uploads/init"},
    {"workspaceAgentSelection", "/api/workspaces/{workspace_id}/agent-selection"},
    {"workspaceMemorySelection", "/api/workspaces/{workspace_id}/memory-selection"},
    {"devAgentModels", "/api/dev/agent/models"},
    {"devAgentTurn", "/api/dev/agent/turn"},
    {"developerMcpTestCatalog", "/api/developer/mcp-test/catalog"},
};

const size_t ev_path_count = sizeof(ev_paths) / sizeof(ev_paths[0]);

const char *ev_path(const char *name)
{
    for (size_t i = 0; i < ev_path_count; i++) {
        if (strcmp(ev_paths[i].name, name) == 0) {
            return ev_paths[i].path;
        }
    }
    return NULL;
}

char *ev_fill_path(const char *template_path, const char *name, const char *value)
{
    if (!template_path || !name || !value) {
        return NULL;
    }
    ev_buf placeholder;
    ev_buf_init(&placeholder);
    if (ev_buf_printf(&placeholder, "{%s}", name) != 0) {
        ev_buf_reset(&placeholder);
        return NULL;
    }
    const char *at = strstr(template_path, placeholder.data);
    if (!at) {
        ev_buf_reset(&placeholder);
        return NULL;
    }
    char *encoded = ev_percent_encode(value);
    if (!encoded) {
        ev_buf_reset(&placeholder);
        return NULL;
    }
    ev_buf out;
    ev_buf_init(&out);
    int failed = ev_buf_append(&out, template_path, (size_t)(at - template_path)) != 0 ||
                 ev_buf_append_str(&out, encoded) != 0 ||
                 ev_buf_append_str(&out, at + placeholder.len) != 0;
    free(encoded);
    ev_buf_reset(&placeholder);
    if (failed) {
        ev_buf_reset(&out);
        return NULL;
    }
    return ev_buf_release(&out);
}

/* ===================================================================== */
/* Validation                                                            */
/* ===================================================================== */

/*
 * Kept to what is cheap and certain: a required argument that is blank, and a
 * path segment that would change which resource is addressed. Anything the
 * server decides -- entitlement, quota, whether a workspace exists -- is left
 * to the server, because a client that guesses at those will eventually
 * refuse a call the server would have allowed.
 */

static bool ev_has_text(const char *value)
{
    if (!value) {
        return false;
    }
    for (const char *at = value; *at; at++) {
        if (*at != ' ' && *at != '\t' && *at != '\r' && *at != '\n') {
            return true;
        }
    }
    return false;
}

static bool ev_is_hex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/**
 * The canonical RFC 4122 shape, 8-4-4-4-12.
 *
 * Stricter than Java's UUID.fromString, which also accepts abbreviated groups
 * such as "1-1-1-1-1". Every id the gateway issues is canonical, and being
 * strict here means a mistyped id fails with a clear local message instead of
 * a 404 the caller has to interpret.
 */
static bool ev_is_uuid(const char *value)
{
    static const size_t hyphens[] = {8, 13, 18, 23};
    if (!value || strlen(value) != 36) {
        return false;
    }
    for (size_t i = 0; i < 36; i++) {
        bool expect_hyphen = false;
        for (size_t h = 0; h < sizeof(hyphens) / sizeof(hyphens[0]); h++) {
            if (i == hyphens[h]) {
                expect_hyphen = true;
            }
        }
        if (expect_hyphen) {
            if (value[i] != '-') {
                return false;
            }
        } else if (!ev_is_hex(value[i])) {
            return false;
        }
    }
    return true;
}

/*
 * These return, so they belong at the top of a function, before anything has
 * been allocated.
 */
#define EV_NEED_TEXT(value, name)                                              \
    do {                                                                       \
        if (!ev_has_text(value)) {                                             \
            return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT,              \
                            "INVALID_ARGUMENT", "%s is required", (name));     \
        }                                                                      \
    } while (0)

#define EV_NEED_UUID(value, name)                                              \
    do {                                                                       \
        EV_NEED_TEXT((value), (name));                                         \
        if (!ev_is_uuid(value)) {                                              \
            return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT,              \
                            "INVALID_ARGUMENT",                                \
                            "%s must be a UUID, received \"%s\"", (name),      \
                            (value));                                          \
        }                                                                      \
    } while (0)

/** Optional UUID: NULL and blank are "omit", anything else must be a UUID. */
#define EV_CHECK_OPTIONAL_UUID(value, name)                                    \
    do {                                                                       \
        if (ev_has_text(value) && !ev_is_uuid(value)) {                        \
            return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT,              \
                            "INVALID_ARGUMENT",                                \
                            "%s must be a UUID, received \"%s\"", (name),      \
                            (value));                                          \
        }                                                                      \
    } while (0)

/* ===================================================================== */
/* Request helpers                                                       */
/* ===================================================================== */

/**
 * Send `method path`, optionally with a CALLER-supplied idempotency key.
 *
 * A NULL key does not mean "send no header". Since 0.1.6 the transport mints
 * one for every unsafe method, because the gateway requires it. What a NULL
 * here does mean is that the key is not the caller's, and therefore must not
 * make an unsafe method retryable -- that distinction is kept in client.c.
 */
static eventium_status ev_call_keyed(eventium_client_t *client, const char *method,
                                     const char *path, const char *json_body,
                                     const char *idempotency_key,
                                     eventium_json_t **out, eventium_error_t **error)
{
    if (!path) {
        /* Only reachable through a bad ev_path() name, which the coverage
         * test catches; still better than passing NULL to the transport. */
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "no path for this operation");
    }
    eventium_request_t *request = NULL;
    eventium_status status = eventium_request_new(method, path, &request, error);
    if (status != EVENTIUM_OK) {
        return status;
    }
    if (json_body) {
        status = eventium_request_set_json_body(request, json_body, error);
    }
    if (status == EVENTIUM_OK && ev_has_text(idempotency_key)) {
        status = eventium_request_set_idempotency_key(request, idempotency_key,
                                                      error);
    }
    if (status == EVENTIUM_OK) {
        status = eventium_send(client, request, out, error);
    }
    eventium_request_free(request);
    return status;
}

eventium_status ev_call(eventium_client_t *client, const char *method,
                        const char *path, const char *json_body,
                        eventium_json_t **out, eventium_error_t **error)
{
    return ev_call_keyed(client, method, path, json_body, NULL, out, error);
}

/**
 * A request body under construction.
 *
 * Collecting failures in a flag rather than checking each setter keeps the
 * operations readable; ev_body_send reports before anything is sent.
 */
typedef struct {
    eventium_json_t *object;
    bool failed;
    const char *invalid_key;
} ev_body;

static void ev_body_init(ev_body *body)
{
    body->object = ev_json_new(EVENTIUM_JSON_OBJECT);
    body->failed = body->object == NULL;
    body->invalid_key = NULL;
}

static void ev_body_put(ev_body *body, const char *key, eventium_json_t *value)
{
    if (body->failed || !value) {
        eventium_json_free(value);
        body->failed = true;
        return;
    }
    if (ev_json_object_set(body->object, key, value) != 0) {
        /* ev_json_object_set does not take ownership when it fails. */
        eventium_json_free(value);
        body->failed = true;
    }
}

/** Set a string member. A NULL value is an omitted field, not an error. */
static void ev_body_str(ev_body *body, const char *key, const char *value)
{
    if (!value) {
        return;
    }
    ev_body_put(body, key, ev_json_new_string(value));
}

static void ev_body_bool(ev_body *body, const char *key, bool value)
{
    ev_body_put(body, key, ev_json_new_bool(value));
}

/** Set an array of strings. A NULL list is omitted; an empty one is sent. */
static void ev_body_strings(ev_body *body, const char *key,
                            const char *const *values, size_t count)
{
    if (!values) {
        return;
    }
    eventium_json_t *array = ev_json_new(EVENTIUM_JSON_ARRAY);
    if (!array) {
        body->failed = true;
        return;
    }
    for (size_t i = 0; i < count; i++) {
        eventium_json_t *item = ev_json_new_string(values[i] ? values[i] : "");
        if (!item || ev_json_array_push(array, item) != 0) {
            eventium_json_free(item);
            eventium_json_free(array);
            body->failed = true;
            return;
        }
    }
    ev_body_put(body, key, array);
}

/**
 * Nest a caller-supplied JSON document under `key`.
 *
 * The text is parsed to prove it is well formed before it is embedded:
 * splicing unvalidated text into a body would let a malformed fragment
 * corrupt the whole request, and the server would report that as a schema
 * error on a field the caller never touched.
 */
static void ev_body_json(ev_body *body, const char *key, const char *json_text)
{
    if (!json_text) {
        return;
    }
    eventium_json_t *parsed = NULL;
    if (eventium_json_parse(json_text, SIZE_MAX, &parsed, NULL) != EVENTIUM_OK) {
        body->failed = true;
        body->invalid_key = key;
        return;
    }
    ev_body_put(body, key, parsed);
}

/** Serialise, send, and release the body. */
static eventium_status ev_body_send_keyed(eventium_client_t *client,
                                          const char *method, const char *path,
                                          ev_body *body,
                                          const char *idempotency_key,
                                          eventium_json_t **out,
                                          eventium_error_t **error)
{
    if (body->failed) {
        const char *key = body->invalid_key;
        eventium_json_free(body->object);
        body->object = NULL;
        if (key) {
            return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                            "%s must be valid JSON", key);
        }
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building the request body");
    }
    char *text = NULL;
    eventium_status status = eventium_json_write(body->object, &text, error);
    eventium_json_free(body->object);
    body->object = NULL;
    if (status != EVENTIUM_OK) {
        return status;
    }
    status = ev_call_keyed(client, method, path, text, idempotency_key, out, error);
    eventium_string_free(text);
    return status;
}

static eventium_status ev_body_send(eventium_client_t *client, const char *method,
                                    const char *path, ev_body *body,
                                    eventium_json_t **out, eventium_error_t **error)
{
    return ev_body_send_keyed(client, method, path, body, NULL, out, error);
}

/**
 * Send a caller-supplied JSON object as the entire body.
 *
 * Used where the contract publishes no request schema. Refusing an empty body
 * is the one rule that is safe to apply without one; inventing field names is
 * not. The caller's exact bytes are forwarded once they are proven to be a
 * non-empty object.
 */
static eventium_status ev_call_object_keyed(eventium_client_t *client,
                                            const char *method, const char *path,
                                            const char *json_text,
                                            const char *name,
                                            const char *idempotency_key,
                                            eventium_json_t **out,
                                            eventium_error_t **error)
{
    eventium_json_t *parsed = NULL;
    if (!ev_has_text(json_text) ||
        eventium_json_parse(json_text, SIZE_MAX, &parsed, NULL) != EVENTIUM_OK) {
        eventium_json_free(parsed);
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "%s must be a JSON object", name);
    }
    bool usable = eventium_json_type_of(parsed) == EVENTIUM_JSON_OBJECT &&
                  eventium_json_object_size(parsed) > 0;
    eventium_json_free(parsed);
    if (!usable) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "%s must be a non-empty JSON object", name);
    }
    return ev_call_keyed(client, method, path, json_text, idempotency_key, out,
                         error);
}

static eventium_status ev_call_object(eventium_client_t *client, const char *method,
                                      const char *path, const char *json_text,
                                      const char *name, eventium_json_t **out,
                                      eventium_error_t **error)
{
    return ev_call_object_keyed(client, method, path, json_text, name, NULL, out,
                                error);
}

/* ===================================================================== */
/* Health and platform                                                   */
/* ===================================================================== */

eventium_status eventium_health(eventium_client_t *c, eventium_json_t **out,
                               eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("health"), NULL, out, error);
}

eventium_status eventium_health_dependencies(eventium_client_t *c,
                                             eventium_json_t **out,
                                             eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("healthDeps"), NULL, out, error);
}

eventium_status eventium_public_config(eventium_client_t *c, eventium_json_t **out,
                                       eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("publicConfig"), NULL, out, error);
}

bool eventium_health_is_ok(const eventium_json_t *health)
{
    const eventium_json_t *ok = eventium_json_get(health, "ok");
    if (ok && eventium_json_type_of(ok) == EVENTIUM_JSON_BOOL) {
        return eventium_json_bool(ok, false);
    }
    const eventium_json_t *status = eventium_json_get(health, "status");
    if (status && eventium_json_type_of(status) == EVENTIUM_JSON_BOOL) {
        return eventium_json_bool(status, false);
    }
    const char *text = eventium_json_string(status, "");
    /* The same four spellings the other SDKs accept. Anything else reads as
     * not healthy rather than being guessed at. */
    static const char *const healthy[] = {"ok", "healthy", "pass", "up", NULL};
    for (size_t i = 0; healthy[i]; i++) {
        if (ev_str_eq_ci(text, healthy[i])) {
            return true;
        }
    }
    return false;
}

/* ===================================================================== */
/* Identity                                                              */
/* ===================================================================== */

eventium_status eventium_me_scopes(eventium_client_t *c, eventium_json_t **out,
                                   eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("meScopes"), NULL, out, error);
}

eventium_status eventium_me_capabilities(eventium_client_t *c,
                                         const char *workspace_id,
                                         eventium_json_t **out,
                                         eventium_error_t **error)
{
    eventium_request_t *request = NULL;
    eventium_status status = eventium_request_new("GET", ev_path("meCapabilities"),
                                                  &request, error);
    if (status != EVENTIUM_OK) {
        return status;
    }
    if (ev_has_text(workspace_id)) {
        status = eventium_request_add_query(request, "workspace_id", workspace_id,
                                            error);
    }
    if (status == EVENTIUM_OK) {
        status = eventium_send(c, request, out, error);
    }
    eventium_request_free(request);
    return status;
}

bool eventium_capabilities_allow(const eventium_json_t *document,
                                 const char *capability)
{
    if (!document || !capability) {
        return false;
    }
    const eventium_json_t *capabilities = eventium_json_get(document, "capabilities");
    const eventium_json_t *value = eventium_json_get(capabilities, capability);
    if (!value) {
        /* Absence of the KEY is what means "not granted". */
        return false;
    }
    if (eventium_json_type_of(value) == EVENTIUM_JSON_OBJECT) {
        const eventium_json_t *granted = eventium_json_get(value, "granted");
        if (!granted) {
            granted = eventium_json_get(value, "active");
        }
        if (!granted) {
            /* Present with neither flag: the document mentions it, so it is
             * granted. */
            return true;
        }
        return eventium_json_bool(granted, false);
    }
    return eventium_json_type_of(value) == EVENTIUM_JSON_BOOL &&
           eventium_json_bool(value, false);
}

eventium_status eventium_verify_credential(eventium_client_t *c, bool *accepted,
                                           eventium_error_t **error)
{
    if (!accepted) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "accepted must not be NULL");
    }
    *accepted = false;
    eventium_json_t *scopes = NULL;
    eventium_error_t *failure = NULL;
    eventium_status status = eventium_me_scopes(c, &scopes, &failure);
    if (status == EVENTIUM_OK) {
        eventium_json_free(scopes);
        *accepted = true;
        return EVENTIUM_OK;
    }
    if (status == EVENTIUM_ERR_HTTP && eventium_error_http_status(failure) == 401) {
        /* A genuine rejection: answer the question and report success. */
        eventium_error_free(failure);
        return EVENTIUM_OK;
    }
    /*
     * Anything else is a different answer. Collapsing "the gateway is down"
     * into "your key is wrong" is how a service tells a user to rotate a
     * credential that was fine.
     */
    return ev_fail(error, failure);
}

/* ===================================================================== */
/* API keys                                                              */
/* ===================================================================== */

eventium_status eventium_api_keys_list(eventium_client_t *c, eventium_json_t **out,
                                       eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("apiKeys"), NULL, out, error);
}

eventium_status eventium_api_keys_create(eventium_client_t *c, const char *name,
                                         const char *const *scopes,
                                         size_t scope_count, eventium_json_t **out,
                                         eventium_error_t **error)
{
    EV_NEED_TEXT(name, "name");
    ev_body body;
    ev_body_init(&body);
    ev_body_str(&body, "name", name);
    if (scopes && scope_count > 0) {
        ev_body_strings(&body, "scopes", scopes, scope_count);
    }
    return ev_body_send(c, "POST", ev_path("apiKeys"), &body, out, error);
}

eventium_status eventium_api_keys_delete(eventium_client_t *c, const char *key_id,
                                         eventium_json_t **out,
                                         eventium_error_t **error)
{
    EV_NEED_TEXT(key_id, "key_id");
    char *path = ev_fill_path(ev_path("apiKeyItem"), "key_id", key_id);
    if (!path) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building the path");
    }
    eventium_status status = ev_call(c, "DELETE", path, NULL, out, error);
    free(path);
    return status;
}

/* ===================================================================== */
/* Webhooks                                                              */
/* ===================================================================== */

eventium_status eventium_webhook_event_types(eventium_client_t *c,
                                             eventium_json_t **out,
                                             eventium_error_t **error)
{
    /* The whole document is returned; the list is under "events". */
    return ev_call(c, "GET", ev_path("webhookEvents"), NULL, out, error);
}

eventium_status eventium_webhook_endpoints_list(eventium_client_t *c,
                                                eventium_json_t **out,
                                                eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("webhookEndpoints"), NULL, out, error);
}

eventium_status eventium_webhook_endpoint_create(eventium_client_t *c,
                                                 const char *url,
                                                 const char *const *events,
                                                 size_t event_count,
                                                 const char *description,
                                                 eventium_json_t **out,
                                                 eventium_error_t **error)
{
    EV_NEED_TEXT(url, "url");
    if (!events || event_count == 0) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "events must name at least one event type");
    }
    /*
     * Refuse a plaintext destination outside localhost. A delivery carries
     * tenant data and the signature that authenticates it; sending both
     * unencrypted over the public internet discloses both. The same rule the
     * client applies to its own base_url, from the same two functions.
     */
    char *scheme = NULL;
    char *host = NULL;
    if (ev_split_url(url, &scheme, &host) != 0) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "url must be an absolute http(s) URL, received \"%s\"", url);
    }
    bool insecure = ev_str_eq_ci(scheme, "http") && !ev_host_is_local(host);
    bool unsupported = !ev_str_eq_ci(scheme, "http") && !ev_str_eq_ci(scheme, "https");
    free(scheme);
    free(host);
    if (unsupported) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "url must be http:// or https://, received \"%s\"", url);
    }
    if (insecure) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "refusing a plaintext webhook destination outside localhost: "
                        "a delivery carries tenant data and its signature. Use "
                        "https:// for \"%s\"", url);
    }

    ev_body body;
    ev_body_init(&body);
    ev_body_str(&body, "url", url);
    ev_body_strings(&body, "events", events, event_count);
    if (ev_has_text(description)) {
        ev_body_str(&body, "description", description);
    }
    return ev_body_send(c, "POST", ev_path("webhookEndpoints"), &body, out, error);
}

eventium_status eventium_webhook_endpoint_update(eventium_client_t *c,
                                                 const char *endpoint_id,
                                                 const char *url,
                                                 const char *const *events,
                                                 size_t event_count,
                                                 const bool *active,
                                                 eventium_json_t **out,
                                                 eventium_error_t **error)
{
    EV_NEED_TEXT(endpoint_id, "endpoint_id");
    if (!ev_has_text(url) && !events && !active) {
        /* An empty PATCH would be a request that changes nothing, which the
         * caller almost certainly did not mean. */
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "an update must change url, events or active");
    }
    char *path = ev_fill_path(ev_path("webhookEndpointItem"), "endpoint_id",
                              endpoint_id);
    if (!path) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building the path");
    }
    ev_body body;
    ev_body_init(&body);
    if (ev_has_text(url)) {
        ev_body_str(&body, "url", url);
    }
    if (events) {
        ev_body_strings(&body, "events", events, event_count);
    }
    if (active) {
        ev_body_bool(&body, "active", *active);
    }
    eventium_status status = ev_body_send(c, "PATCH", path, &body, out, error);
    free(path);
    return status;
}

eventium_status eventium_webhook_endpoint_delete(eventium_client_t *c,
                                                 const char *endpoint_id, bool hard,
                                                 eventium_json_t **out,
                                                 eventium_error_t **error)
{
    EV_NEED_TEXT(endpoint_id, "endpoint_id");
    char *path = ev_fill_path(ev_path("webhookEndpointItem"), "endpoint_id",
                              endpoint_id);
    if (!path) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building the path");
    }
    eventium_request_t *request = NULL;
    eventium_status status = eventium_request_new("DELETE", path, &request, error);
    free(path);
    if (status != EVENTIUM_OK) {
        return status;
    }
    if (hard) {
        /* Omitted rather than sent as false: the default is the reversible
         * deactivation, and that is the safer thing to request by accident. */
        status = eventium_request_add_query(request, "hard", "true", error);
    }
    if (status == EVENTIUM_OK) {
        status = eventium_send(c, request, out, error);
    }
    eventium_request_free(request);
    return status;
}

eventium_status eventium_webhook_deliveries(eventium_client_t *c, int limit,
                                            eventium_json_t **out,
                                            eventium_error_t **error)
{
    eventium_request_t *request = NULL;
    eventium_status status = eventium_request_new("GET", ev_path("webhookDeliveries"),
                                                  &request, error);
    if (status != EVENTIUM_OK) {
        return status;
    }
    if (limit > 0) {
        char text[32];
        (void)snprintf(text, sizeof(text), "%d", limit);
        status = eventium_request_add_query(request, "limit", text, error);
    }
    if (status == EVENTIUM_OK) {
        status = eventium_send(c, request, out, error);
    }
    eventium_request_free(request);
    return status;
}

eventium_status eventium_webhook_send_test(eventium_client_t *c,
                                           const char *event_type,
                                           const char *data_json,
                                           const char *endpoint_id,
                                           eventium_json_t **out,
                                           eventium_error_t **error)
{
    ev_body body;
    ev_body_init(&body);
    ev_body_str(&body, "event_type",
                ev_has_text(event_type) ? event_type : "webhook.test");
    ev_body_json(&body, "data", data_json);
    if (ev_has_text(endpoint_id)) {
        ev_body_str(&body, "endpoint_id", endpoint_id);
    }
    return ev_body_send(c, "POST", ev_path("webhookTest"), &body, out, error);
}

/* ===================================================================== */
/* Chat                                                                  */
/* ===================================================================== */

eventium_status eventium_chat_threads_list(eventium_client_t *c,
                                           eventium_json_t **out,
                                           eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("chatThreads"), NULL, out, error);
}

/**
 * The `mode` enum of POST /api/chat/stream.
 *
 * A DIFFERENT closed set from thread creation's "single"/"multi" below.
 * Adjacent operations, different enumerations: sending a thread mode here is
 * a 422 from the gateway, so it is refused locally instead. The server treats
 * `mode` as OPTIONAL and defaults it to "auto", so this validates a value
 * that was supplied and never demands one.
 */
static bool ev_is_stream_mode(const char *value)
{
    return ev_str_eq_ci(value, "auto") || ev_str_eq_ci(value, "write") ||
           ev_str_eq_ci(value, "rule");
}

const char *eventium_chat_thread_id(const eventium_json_t *response)
{
    if (!response) {
        return NULL;
    }
    /*
     * POST /api/chat/threads answers with an ENVELOPE:
     *
     *   {"schema_version": "1.0", "thread": {..., "id": "<uuid>"}}
     *
     * Reading "id" off the outer object yields nothing, and nothing fails --
     * the caller simply receives a null id from a successful create. Measured
     * on the java and kotlin SDKs on 2026-12-11, where exactly that happened
     * on every call and no test caught it, because the fixtures returned the
     * id flat.
     *
     * Both shapes are accepted: several fixtures and some gateway responses
     * are flat, and a helper that handled only the envelope would move the
     * bug rather than fix it. This SDK hands back the whole decoded document
     * from create, so it never had the defect itself -- this exists so the
     * documented flow (create a thread, then stream against its id) can be
     * written correctly in C without every caller rediscovering the envelope.
     */
    const eventium_json_t *thread = eventium_json_get(response, "thread");
    const eventium_json_t *holder = thread ? thread : response;
    const eventium_json_t *id = eventium_json_get(holder, "id");
    if (!id) {
        /* Some collection shapes name it thread_id; the gateway is not
         * uniform and this costs one lookup. */
        id = eventium_json_get(holder, "thread_id");
    }
    return eventium_json_string(id, NULL);
}

eventium_status eventium_chat_thread_create_ex(eventium_client_t *c, const char *mode,
                                               const char *client_thread_id,
                                               const char *title,
                                               const char *workspace_id,
                                               const char *project_id,
                                               const char *channel_id,
                                               const char *idempotency_key,
                                               eventium_json_t **out,
                                               eventium_error_t **error)
{
    EV_CHECK_OPTIONAL_UUID(client_thread_id, "client_thread_id");
    EV_CHECK_OPTIONAL_UUID(workspace_id, "workspace_id");
    EV_CHECK_OPTIONAL_UUID(project_id, "project_id");
    EV_CHECK_OPTIONAL_UUID(channel_id, "channel_id");

    /*
     * The gateway stores client_thread_id as the thread's source_id, so
     * re-sending the same value returns the existing thread rather than
     * creating a second one. That is what makes a retried create safe, so one
     * is minted here when the caller has none.
     */
    char *minted = NULL;
    if (!ev_has_text(client_thread_id)) {
        minted = ev_uuid4();
        if (!minted) {
            return ev_failf(error, EVENTIUM_ERR_CONFIG, "NO_RANDOM_SOURCE",
                            "no cryptographic random source is available to mint "
                            "client_thread_id; pass one explicitly");
        }
    }

    ev_body body;
    ev_body_init(&body);
    /* schema_version is pinned by the contract and is not a caller choice. */
    ev_body_str(&body, "schema_version", "1.0");
    ev_body_str(&body, "client_thread_id", minted ? minted : client_thread_id);
    ev_body_str(&body, "mode", ev_has_text(mode) ? mode : "single");
    if (ev_has_text(title)) {
        ev_body_str(&body, "title", title);
    }
    if (ev_has_text(workspace_id)) {
        ev_body_str(&body, "workspace_id", workspace_id);
    }
    if (ev_has_text(project_id)) {
        ev_body_str(&body, "project_id", project_id);
    }
    if (ev_has_text(channel_id)) {
        ev_body_str(&body, "channel_id", channel_id);
    }
    eventium_status status = ev_body_send_keyed(c, "POST", ev_path("chatThreads"),
                                                &body, idempotency_key, out, error);
    free(minted);
    return status;
}

eventium_status eventium_chat_thread_create(eventium_client_t *c, const char *mode,
                                            const char *client_thread_id,
                                            const char *title,
                                            const char *workspace_id,
                                            const char *project_id,
                                            const char *channel_id,
                                            eventium_json_t **out,
                                            eventium_error_t **error)
{
    return eventium_chat_thread_create_ex(c, mode, client_thread_id, title,
                                          workspace_id, project_id, channel_id,
                                          NULL, out, error);
}

eventium_status eventium_chat_stream_ex(eventium_client_t *c, const char *message,
                                        const char *thread_id, const char *mode,
                                        const char *client_request_id,
                                        const char *message_id,
                                        const char *workspace_id,
                                        const char *context_json,
                                        const char *rule_json,
                                        const char *last_event_id,
                                        const char *idempotency_key,
                                        eventium_stream_t **out,
                                        eventium_error_t **error)
{
    EV_NEED_TEXT(message, "message");
    /*
     * REQUIRED since 0.1.6, and it used to be optional. A turn happens inside
     * a thread: without thread_id the gateway answers 422 and names it, so
     * every one-argument call this SDK documented could not succeed. Raising
     * here turns that into a sentence naming the missing argument, before a
     * request is spent.
     */
    EV_NEED_UUID(thread_id, "thread_id");
    EV_CHECK_OPTIONAL_UUID(workspace_id, "workspace_id");
    EV_CHECK_OPTIONAL_UUID(client_request_id, "client_request_id");
    EV_CHECK_OPTIONAL_UUID(message_id, "message_id");
    if (ev_has_text(mode) && !ev_is_stream_mode(mode)) {
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "mode must be one of auto, rule, write, received "
                        "\"%s\" (the single/multi enum belongs to thread "
                        "creation and is refused here)",
                        mode);
    }

    /*
     * client_request_id is the turn's DURABLE EXECUTION IDENTITY, not a trace
     * id, and it is TOP-LEVEL rather than a member of message. The gateway
     * uses it to decide whether an arriving request is a new turn or a
     * reconnect to one already running, so a reconnect carrying an unknown
     * value makes the server dispatch a SECOND execution instead of
     * re-attaching -- a silent duplicate run rather than a visible error.
     * Mint once per logical turn and re-send the same value when resuming.
     */
    char *minted_request_id = NULL;
    if (!ev_has_text(client_request_id)) {
        minted_request_id = ev_uuid4();
        if (!minted_request_id) {
            return ev_failf(error, EVENTIUM_ERR_CONFIG, "NO_RANDOM_SOURCE",
                            "no cryptographic random source is available to "
                            "mint client_request_id; pass one explicitly");
        }
    }
    /*
     * message.id is required by the server but is NOT surfaced at the top
     * level of the published schema, so a reader of the contract alone would
     * not know to send it.
     */
    char *minted_message_id = NULL;
    if (!ev_has_text(message_id)) {
        minted_message_id = ev_uuid4();
        if (!minted_message_id) {
            free(minted_request_id);
            return ev_failf(error, EVENTIUM_ERR_CONFIG, "NO_RANDOM_SOURCE",
                            "no cryptographic random source is available to "
                            "mint message.id; pass one explicitly");
        }
    }

    ev_body body;
    ev_body_init(&body);
    /* schema_version is pinned by the contract and is not a caller choice. */
    ev_body_str(&body, "schema_version", "1.0");
    ev_body_str(&body, "thread_id", thread_id);
    ev_body_str(&body, "client_request_id",
                minted_request_id ? minted_request_id : client_request_id);

    /*
     * message is an OBJECT. Through 0.1.5 this SDK sent {"message": "<text>"}
     * and the gateway answered 422 VALIDATION_FAILED, "message must be an
     * object." -- measured against production on 2026-12-11. The offline
     * suite never saw it, because the test gateway accepted whatever shape
     * arrived.
     */
    eventium_json_t *message_object = ev_json_new(EVENTIUM_JSON_OBJECT);
    if (message_object) {
        eventium_json_t *id_value = ev_json_new_string(
            minted_message_id ? minted_message_id : message_id);
        eventium_json_t *content_value = ev_json_new_string(message);
        if (!id_value || !content_value ||
            ev_json_object_set(message_object, "id", id_value) != 0) {
            eventium_json_free(id_value);
            eventium_json_free(content_value);
            eventium_json_free(message_object);
            message_object = NULL;
        } else if (ev_json_object_set(message_object, "content",
                                      content_value) != 0) {
            eventium_json_free(content_value);
            eventium_json_free(message_object);
            message_object = NULL;
        }
    }
    ev_body_put(&body, "message", message_object);

    ev_body_str(&body, "mode", ev_has_text(mode) ? mode : "auto");
    if (ev_has_text(workspace_id)) {
        /*
         * Not in the contract's schema for this operation -- it belongs to
         * thread creation. Still forwarded, because it was already being
         * sent and removing it would break a caller for no measured gain.
         */
        ev_body_str(&body, "workspace_id", workspace_id);
    }
    ev_body_json(&body, "context", context_json);
    ev_body_json(&body, "rule", rule_json);

    free(minted_request_id);
    free(minted_message_id);

    if (body.failed) {
        const char *invalid = body.invalid_key;
        eventium_json_free(body.object);
        if (invalid) {
            return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT,
                            "INVALID_ARGUMENT", "%s must be valid JSON", invalid);
        }
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building the request body");
    }
    char *text = NULL;
    eventium_status status = eventium_json_write(body.object, &text, error);
    eventium_json_free(body.object);
    if (status != EVENTIUM_OK) {
        return status;
    }
    status = ev_stream_open_internal(c, ev_path("chatStream"), text, last_event_id,
                                     idempotency_key, out, error);
    eventium_string_free(text);
    return status;
}

eventium_status eventium_chat_stream(eventium_client_t *c, const char *message,
                                     const char *thread_id,
                                     const char *workspace_id,
                                     const char *last_event_id,
                                     eventium_stream_t **out,
                                     eventium_error_t **error)
{
    return eventium_chat_stream_ex(c, message, thread_id, NULL, NULL, NULL,
                                   workspace_id, NULL, NULL, last_event_id, NULL,
                                   out, error);
}

/* ===================================================================== */
/* MCP, skills, marketplace                                              */
/* ===================================================================== */

eventium_status eventium_mcp_tools_list(eventium_client_t *c, eventium_json_t **out,
                                        eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("mcpTools"), NULL, out, error);
}

eventium_status eventium_mcp_tool_install(eventium_client_t *c, const char *tool,
                                          const char *scope, eventium_json_t **out,
                                          eventium_error_t **error)
{
    EV_NEED_TEXT(tool, "tool");
    ev_body body;
    ev_body_init(&body);
    ev_body_str(&body, "tool", tool);
    if (ev_has_text(scope)) {
        ev_body_str(&body, "scope", scope);
    }
    return ev_body_send(c, "POST", ev_path("mcpToolsInstall"), &body, out, error);
}

eventium_status eventium_mcp_tool_invoke(eventium_client_t *c, const char *tool,
                                         const char *arguments_json,
                                         eventium_json_t **out,
                                         eventium_error_t **error)
{
    EV_NEED_TEXT(tool, "tool");
    ev_body body;
    ev_body_init(&body);
    ev_body_str(&body, "tool", tool);
    ev_body_json(&body, "arguments", arguments_json);
    return ev_body_send(c, "POST", ev_path("mcpToolsInvoke"), &body, out, error);
}

eventium_status eventium_skills_list(eventium_client_t *c, eventium_json_t **out,
                                     eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("skills"), NULL, out, error);
}

eventium_status eventium_skill_install(eventium_client_t *c, const char *skill,
                                       const char *scope, eventium_json_t **out,
                                       eventium_error_t **error)
{
    EV_NEED_TEXT(skill, "skill");
    ev_body body;
    ev_body_init(&body);
    ev_body_str(&body, "skill", skill);
    if (ev_has_text(scope)) {
        ev_body_str(&body, "scope", scope);
    }
    return ev_body_send(c, "POST", ev_path("skillsInstall"), &body, out, error);
}

eventium_status eventium_marketplace_listings(eventium_client_t *c,
                                              eventium_json_t **out,
                                              eventium_error_t **error)
{
    return ev_call(c, "GET", ev_path("marketplaceListings"), NULL, out, error);
}

eventium_status eventium_marketplace_listing_create(eventium_client_t *c,
                                                    const char *listing_json,
                                                    eventium_json_t **out,
                                                    eventium_error_t **error)
{
    return ev_call_object(c, "POST", ev_path("marketplaceListings"), listing_json,
                          "listing_json", out, error);
}

eventium_status eventium_marketplace_install(eventium_client_t *c,
                                             const char *listing_id,
                                             const char *options_json,
                                             eventium_json_t **out,
                                             eventium_error_t **error)
{
    EV_NEED_TEXT(listing_id, "listing_id");
    char *path = ev_fill_path(ev_path("marketplaceInstall"), "listing_id", listing_id);
    if (!path) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building the path");
    }
    eventium_status status;
    if (ev_has_text(options_json)) {
        status = ev_call_object(c, "POST", path, options_json, "options_json", out,
                                error);
    } else {
        status = ev_call(c, "POST", path, NULL, out, error);
    }
    free(path);
    return status;
}

/* ===================================================================== */
/* Documents, media, workspaces                                          */
/* ===================================================================== */

eventium_status eventium_documents_ingest(eventium_client_t *c, const char *content,
                                          const char *url, const char *title,
                                          const char *workspace_id,
                                          const char *project_id,
                                          eventium_json_t **out,
                                          eventium_error_t **error)
{
    bool has_content = ev_has_text(content);
    bool has_url = ev_has_text(url);
    if (has_content == has_url) {
        /*
         * Sending both leaves it to the server to pick, and which one it
         * picks is not in the contract; sending neither is nothing to ingest.
         */
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "pass exactly one of content or url");
    }
    EV_CHECK_OPTIONAL_UUID(workspace_id, "workspace_id");
    EV_CHECK_OPTIONAL_UUID(project_id, "project_id");

    ev_body body;
    ev_body_init(&body);
    if (has_content) {
        ev_body_str(&body, "content", content);
    } else {
        ev_body_str(&body, "url", url);
    }
    if (ev_has_text(title)) {
        ev_body_str(&body, "title", title);
    }
    if (ev_has_text(workspace_id)) {
        ev_body_str(&body, "workspace_id", workspace_id);
    }
    if (ev_has_text(project_id)) {
        ev_body_str(&body, "project_id", project_id);
    }
    return ev_body_send(c, "POST", ev_path("documentsIngest"), &body, out, error);
}

eventium_status eventium_media_upload_init(eventium_client_t *c,
                                           const char *descriptor_json,
                                           const char *idempotency_key,
                                           eventium_json_t **out,
                                           eventium_error_t **error)
{
    eventium_json_t *parsed = NULL;
    if (!ev_has_text(descriptor_json) ||
        eventium_json_parse(descriptor_json, SIZE_MAX, &parsed, NULL) != EVENTIUM_OK ||
        eventium_json_type_of(parsed) != EVENTIUM_JSON_OBJECT ||
        eventium_json_object_size(parsed) == 0) {
        eventium_json_free(parsed);
        return ev_failf(error, EVENTIUM_ERR_INVALID_ARGUMENT, "INVALID_ARGUMENT",
                        "descriptor_json must be a non-empty JSON object");
    }
    eventium_json_free(parsed);

    eventium_request_t *request = NULL;
    eventium_status status = eventium_request_new("POST", ev_path("mediaUploadsInit"),
                                                  &request, error);
    if (status != EVENTIUM_OK) {
        return status;
    }
    status = eventium_request_set_json_body(request, descriptor_json, error);
    if (status == EVENTIUM_OK && ev_has_text(idempotency_key)) {
        /* An upload init is not idempotent on its own; the key is what makes
         * a retry safe rather than a second upload slot. */
        status = eventium_request_set_idempotency_key(request, idempotency_key, error);
    }
    if (status == EVENTIUM_OK) {
        status = eventium_send(c, request, out, error);
    }
    eventium_request_free(request);
    return status;
}

/*
 * POST, not PUT. The method was measured against production on 2026-12-11:
 * PUT /api/workspaces/<uuid>/agent-selection answers 405 method not allowed,
 * while POST routes. Three of the eleven official SDKs sent PUT; this one did
 * not, and test_conformance now asserts it so a regression fails a test
 * rather than a release.
 */
eventium_status eventium_workspace_select_agent_ex(eventium_client_t *c,
                                                   const char *workspace_id,
                                                   const char *selection_json,
                                                   const char *idempotency_key,
                                                   eventium_json_t **out,
                                                   eventium_error_t **error)
{
    EV_NEED_UUID(workspace_id, "workspace_id");
    char *path = ev_fill_path(ev_path("workspaceAgentSelection"), "workspace_id",
                              workspace_id);
    if (!path) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building the path");
    }
    eventium_status status = ev_call_object_keyed(c, "POST", path, selection_json,
                                                  "selection_json",
                                                  idempotency_key, out, error);
    free(path);
    return status;
}

eventium_status eventium_workspace_select_agent(eventium_client_t *c,
                                                const char *workspace_id,
                                                const char *selection_json,
                                                eventium_json_t **out,
                                                eventium_error_t **error)
{
    return eventium_workspace_select_agent_ex(c, workspace_id, selection_json,
                                              NULL, out, error);
}

eventium_status eventium_workspace_select_memory_ex(eventium_client_t *c,
                                                    const char *workspace_id,
                                                    const char *selection_json,
                                                    const char *idempotency_key,
                                                    eventium_json_t **out,
                                                    eventium_error_t **error)
{
    EV_NEED_UUID(workspace_id, "workspace_id");
    char *path = ev_fill_path(ev_path("workspaceMemorySelection"), "workspace_id",
                              workspace_id);
    if (!path) {
        return ev_failf(error, EVENTIUM_ERR_OUT_OF_MEMORY, "OUT_OF_MEMORY",
                        "out of memory building the path");
    }
    eventium_status status = ev_call_object_keyed(c, "POST", path, selection_json,
                                                  "selection_json",
                                                  idempotency_key, out, error);
    free(path);
    return status;
}

eventium_status eventium_workspace_select_memory(eventium_client_t *c,
                                                 const char *workspace_id,
                                                 const char *selection_json,
                                                 eventium_json_t **out,
                                                 eventium_error_t **error)
{
    return eventium_workspace_select_memory_ex(c, workspace_id, selection_json,
                                               NULL, out, error);
}
