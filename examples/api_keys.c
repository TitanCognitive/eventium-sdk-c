/*
 * List the API keys this credential can see.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 *     export EVENTIUM_API_KEY=evk_...
 *     cc api_keys.c $(pkg-config --cflags --libs eventium) -o api_keys
 *     ./api_keys
 *
 * Note what this does NOT do: it never reads the response's "keys" property
 * by name. GET /api/api-keys returns its collection under "keys", while other
 * collections use "items", "data", "endpoints" and more -- so a caller that
 * hardcodes one property is correct for one endpoint and silently empty for
 * the rest. eventium_json_page_items knows all of them. Reaching past it is
 * how SDK-DEFECT-01 happened.
 */

#include <eventium/eventium.h>

#include <stdio.h>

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
    eventium_json_t *page = NULL;
    eventium_status status;
    int exit_code = 1;

    status = eventium_global_init(&error);
    if (status != EVENTIUM_OK) {
        return report("global init", status, error);
    }

    status = eventium_config_new(&config, &error);
    if (status != EVENTIUM_OK) {
        exit_code = report("config", status, error);
        goto done;
    }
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

    /* Checks that a credential is configured, not that it is accepted -- only
     * a request can establish that. Failing here gives a usable message
     * instead of a 401 the user has to decode. */
    if (!eventium_client_is_authenticated(client)) {
        fprintf(stderr, "No credential. Set EVENTIUM_API_KEY or "
                        "EVENTIUM_BEARER_TOKEN.\n");
        exit_code = 2;
        goto done;
    }

    status = eventium_api_keys_list(client, &page, &error);
    if (status != EVENTIUM_OK) {
        exit_code = report("GET /api/api-keys", status, error);
        goto done;
    }

    {
        const eventium_json_t *items = eventium_json_page_items(page);
        size_t count = eventium_json_array_length(items);
        size_t i;

        printf("%zu key%s\n", count, count == 1 ? "" : "s");
        for (i = 0; i < count; i++) {
            const eventium_json_t *key = eventium_json_at(items, i);
            /* The secret is returned once, at creation, and never again --
             * so there is nothing here to redact. */
            printf("  %-28s %-24s %s\n",
                   eventium_json_string(eventium_json_get(key, "id"), "(no id)"),
                   eventium_json_string(eventium_json_get(key, "name"), "(unnamed)"),
                   eventium_json_string(eventium_json_get(key, "created_at"), ""));
        }
        exit_code = 0;
    }

done:
    eventium_json_free(page);
    eventium_client_free(client);
    eventium_config_free(config);
    eventium_global_cleanup();
    return exit_code;
}
