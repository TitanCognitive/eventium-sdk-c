/*
 * Is the gateway reachable, and what does this build implement?
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The smallest complete program: no credential is required for /api/health,
 * so this runs against a stock install with nothing configured.
 *
 *     cc health.c $(pkg-config --cflags --libs eventium) -o health
 *     ./health
 *
 * Set EVENTIUM_BASE_URL to point at something other than the public gateway.
 */

#include <eventium/eventium.h>

#include <stdio.h>

/* Every accessor below is NULL-safe and returns "" for a missing field, so
 * this needs no guards even if a call fails without producing an error. */
static int report(const char *what, eventium_status status, eventium_error_t *error)
{
    fprintf(stderr, "%s: %s", what, eventium_status_name(status));
    if (*eventium_error_message(error)) {
        fprintf(stderr, ": %s", eventium_error_message(error));
    }
    if (eventium_error_http_status(error) > 0) {
        fprintf(stderr, " (HTTP %d)", eventium_error_http_status(error));
    }
    if (*eventium_error_request_id(error)) {
        fprintf(stderr, " request_id=%s", eventium_error_request_id(error));
    }
    fputc('\n', stderr);
    eventium_error_free(error);
    return 1;
}

int main(void)
{
    eventium_error_t *error = NULL;
    eventium_config_t *config = NULL;
    eventium_client_t *client = NULL;
    eventium_json_t *health = NULL;
    eventium_status status;
    int exit_code = 1;

    /* The header constant is what this file was compiled against; the
     * function is what is actually linked. Printing both is how a mismatched
     * shared library announces itself instead of misbehaving quietly. */
    printf("eventium %s (headers %s), contract %s\n",
           eventium_version(), EVENTIUM_VERSION_STRING, eventium_contract_version());

    status = eventium_global_init(&error);
    if (status != EVENTIUM_OK) {
        return report("global init", status, error);
    }

    status = eventium_config_new(&config, &error);
    if (status != EVENTIUM_OK) {
        exit_code = report("config", status, error);
        goto done;
    }

    /* Reads EVENTIUM_BASE_URL, EVENTIUM_API_KEY and EVENTIUM_BEARER_TOKEN.
     * None is required here. */
    status = eventium_config_from_env(config, &error);
    if (status != EVENTIUM_OK) {
        exit_code = report("config from env", status, error);
        goto done;
    }

    status = eventium_client_new(config, &client, &error);
    if (status != EVENTIUM_OK) {
        exit_code = report("client", status, error);
        goto done;
    }

    printf("gateway: %s\n", eventium_client_base_url(client));

    status = eventium_health(client, &health, &error);
    if (status != EVENTIUM_OK) {
        exit_code = report("GET /api/health", status, error);
        goto done;
    }

    /* Not `status == EVENTIUM_OK`. A 200 says the gateway answered, not that
     * it is well; the body is what says that, and it has used two different
     * shapes across releases -- which is why this is a library function
     * rather than a field read. */
    if (eventium_health_is_ok(health)) {
        printf("health: ok\n");
        exit_code = 0;
    } else {
        char *body = NULL;
        printf("health: NOT ok\n");
        if (eventium_json_write(health, &body, NULL) == EVENTIUM_OK) {
            printf("%s\n", body);
            eventium_string_free(body);
        }
        exit_code = 1;
    }

done:
    eventium_json_free(health);
    eventium_client_free(client);
    eventium_config_free(config);
    eventium_global_cleanup();
    return exit_code;
}
