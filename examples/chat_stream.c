/*
 * Stream one chat turn and print it as it arrives.
 *
 * Copyright 2026 Titan Virtual Corp.
 * SPDX-License-Identifier: Apache-2.0
 *
 *     export EVENTIUM_API_KEY=evk_...
 *     cc chat_stream.c $(pkg-config --cflags --libs eventium) -o chat_stream
 *     ./chat_stream "what can you do?"
 *
 * The thing worth copying from this file is the end: /api/chat/stream sends
 * its 200 before the first token exists, so a failure arrives INSIDE the
 * stream, and a turn that was cut off looks exactly like one that finished.
 * Checking the HTTP status reports a failed turn as a success with no
 * content. The last block is what distinguishes them.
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

int main(int argc, char **argv)
{
    const char *message = argc > 1 ? argv[1] : "Hello.";
    eventium_error_t *error = NULL;
    eventium_config_t *config = NULL;
    eventium_client_t *client = NULL;
    eventium_stream_t *stream = NULL;
    eventium_json_t *thread = NULL;
    const char *thread_id = NULL;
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
    if (!eventium_client_is_authenticated(client)) {
        fprintf(stderr, "No credential. Set EVENTIUM_API_KEY or "
                        "EVENTIUM_BEARER_TOKEN.\n");
        exit_code = 2;
        goto done;
    }

    /*
     * A TURN HAPPENS INSIDE A THREAD, so create one first and stream against
     * its id. Earlier copies of this example passed NULL for thread_id, and
     * thread_id was optional -- so the request it built could not succeed: the
     * gateway answers 422 VALIDATION_FAILED and names the missing field.
     */
    status = eventium_chat_thread_create(client, NULL, NULL, "example", NULL, NULL,
                                         NULL, &thread, &error);
    if (status != EVENTIUM_OK) {
        exit_code = report("POST /api/chat/threads", status, error);
        goto done;
    }
    /*
     * eventium_chat_thread_id, not eventium_json_get(thread, "id"). The 201 is
     * an ENVELOPE -- {"schema_version":"1.0","thread":{...,"id":"<uuid>"}} --
     * and the published contract declares no schema for it, so reading the top
     * level looks right and silently yields nothing. Two official SDKs shipped
     * exactly that and handed back a null id from every successful create.
     */
    thread_id = eventium_chat_thread_id(thread);
    if (!thread_id) {
        fprintf(stderr, "the thread was created but carried no id\n");
        exit_code = 1;
        goto done;
    }

    /*
     * workspace_id and last_event_id remain optional. RESUMING NEEDS TWO
     * THINGS: last_event_id AND the same client_request_id the interrupted
     * turn used -- use eventium_chat_stream_ex to set it. That id is the
     * turn's execution identity, so reconnecting with a fresh one makes the
     * server dispatch a SECOND execution instead of re-attaching to the
     * first: a silent duplicate run rather than a visible error.
     */
    status = eventium_chat_stream(client, message, thread_id, NULL, NULL, &stream,
                                  &error);
    if (status != EVENTIUM_OK) {
        exit_code = report("POST /api/chat/stream", status, error);
        goto done;
    }

    for (;;) {
        const eventium_json_t *event = NULL;
        const char *text;

        status = eventium_stream_next(stream, &event, &error);
        if (status != EVENTIUM_OK) {
            /* Includes an in-stream `error` event and a stream that stopped
             * early -- both arrive long after the 200. */
            fputc('\n', stdout);
            exit_code = report("stream", status, error);
            goto done;
        }
        if (event == NULL) {
            break; /* end of stream */
        }

        /* Borrowed, and only until the next call. Printed immediately rather
         * than accumulated, which is the point of streaming. */
        text = eventium_event_text(event);
        if (*text) {
            fputs(text, stdout);
            fflush(stdout);
        }
    }
    fputc('\n', stdout);

    /* The stream ended without error, which is still not the same as the turn
     * having finished: a connection dropped between the last delta and the
     * terminal event ends the loop cleanly with a partial answer. Reporting
     * that as success is how a truncated reply gets stored as a complete one. */
    if (!eventium_stream_completed(stream)) {
        fprintf(stderr, "warning: stream ended without its terminal event; "
                        "the answer above is incomplete. Resume from "
                        "last_event_id=%s\n",
                eventium_stream_last_event_id(stream));
        exit_code = 1;
        goto done;
    }

    if (*eventium_stream_request_id(stream)) {
        fprintf(stderr, "request_id=%s\n", eventium_stream_request_id(stream));
    }
    exit_code = 0;

done:
    eventium_stream_free(stream);
    /* thread_id points INTO thread, so it must not outlive it. */
    eventium_json_free(thread);
    eventium_client_free(client);
    eventium_config_free(config);
    eventium_global_cleanup();
    return exit_code;
}
