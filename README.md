# Eventium C SDK

The official C client for the [Eventium API](https://api.eventium.ai).

```c
#include <eventium/eventium.h>

eventium_error_t *error = NULL;
eventium_config_t *config = NULL;
eventium_client_t *client = NULL;
eventium_json_t *scopes = NULL;

eventium_global_init(&error);
eventium_config_new(&config, &error);
eventium_config_from_env(config, &error);      /* EVENTIUM_API_KEY */
eventium_client_new(config, &client, &error);
eventium_config_free(config);

if (eventium_me_scopes(client, &scopes, &error) == EVENTIUM_OK) {
    const eventium_json_t *items = eventium_json_page_items(scopes);
    for (size_t i = 0; i < eventium_json_array_length(items); i++) {
        const eventium_json_t *scope = eventium_json_at(items, i);
        printf("%s %s\n",
               eventium_json_string(eventium_json_get(scope, "kind"), "?"),
               eventium_json_string(eventium_json_get(scope, "id"), "?"));
    }
    eventium_json_free(scopes);
}

eventium_client_free(client);
eventium_global_cleanup();
```

ISO C11. The only third-party dependency is
[libcurl](https://curl.se/libcurl/), which is not bundled.

---

## Installing

There is no package registry for C, so this is built from source:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
cmake --install build --prefix /usr/local
```

You need a C11 compiler, CMake 3.16+, and libcurl's development headers
(`libcurl4-openssl-dev` on Debian/Ubuntu, `libcurl-devel` on Fedora,
`curl` from vcpkg on Windows).

Both consumer paths are intended to work, and the CMake package config exports
them. Neither has yet been built on a machine with libcurl present, so treat
this as the declared interface rather than a verified one:

```cmake
find_package(eventium REQUIRED)
target_link_libraries(app PRIVATE eventium::eventium)
```

```bash
cc app.c $(pkg-config --cflags --libs eventium) -o app
```

To vendor it instead, `add_subdirectory()` works: tests and examples default
to off when this is not the top-level project, so it will not pull its own
test suite into your build.

## What this library covers

One function per operation in the **published Eventium developer contract** —
the document the gateway serves at `https://api.eventium.ai/api/openapi.json`.
Operations the platform implements but does not publish are deliberately
absent; an undocumented route carries no compatibility guarantee, and an SDK
that called one would break its users on a deployment they could not see.
`sdk/python/docs/API-SUPPORT-MATRIX.md` governs that boundary for every
official SDK, this one included.

| Area | Functions |
|---|---|
| Health and platform | `eventium_health`, `eventium_health_dependencies`, `eventium_public_config` |
| Identity | `eventium_me_scopes`, `eventium_me_capabilities`, `eventium_verify_credential` |
| API keys | `eventium_api_keys_list`, `..._create`, `..._delete` |
| Webhooks | `eventium_webhook_event_types`, `..._endpoints_list`, `..._endpoint_create`, `..._endpoint_update`, `..._endpoint_delete`, `..._deliveries`, `..._send_test` |
| Chat | `eventium_chat_threads_list`, `eventium_chat_thread_create`, `eventium_chat_stream` |
| MCP and skills | `eventium_mcp_tools_list`, `..._tool_install`, `..._tool_invoke`, `eventium_skills_list`, `eventium_skill_install` |
| Marketplace | `eventium_marketplace_listings`, `..._listing_create`, `..._install` |
| Documents and media | `eventium_documents_ingest`, `eventium_media_upload_init` |
| Workspace | `eventium_workspace_select_agent`, `eventium_workspace_select_memory` |

`eventium_request_new` / `eventium_send` are public for the same reason: an
operation added to the contract after this release stays reachable without
waiting for a new version of this library.

There is no `projects` collection, because the published contract has none.
Addressable workspace, project and channel contexts come back from
`eventium_me_scopes`.

## Memory and ownership

Three rules cover the whole API.

1. **An out-parameter you were given on `EVENTIUM_OK` is yours.** Free a
   `eventium_json_t *` with `eventium_json_free`, a `char *` with
   `eventium_string_free`, and the handle types with their own `_free`.
2. **Anything returned by a getter is borrowed.** `eventium_json_get`,
   `eventium_json_string`, `eventium_error_message`,
   `eventium_stream_last_event_id` and friends point into something you
   already own. Copy before the owner dies.
3. **A stream event is borrowed until the next call.** The value from
   `eventium_stream_next` is invalidated by the following `..._next` and by
   `eventium_stream_free`.

Every `_free` accepts `NULL`. Every accessor accepts `NULL` and returns a
documented empty value — `""`, `0` or `false` — so a cleanup path does not
need a cascade of guards.

On failure, an out-parameter is left untouched and `*error` is set; you own
the error and free it with `eventium_error_free`. Passing `NULL` for `error`
is allowed when you only care whether it worked.

## Authentication

`eventium_config_from_env` reads `EVENTIUM_API_KEY`, `EVENTIUM_BEARER_TOKEN`
and `EVENTIUM_BASE_URL`; explicit setters called afterwards win.

`eventium_config_set_base_url` **refuses** a plaintext `http://` URL while a
credential is set, unless the host is localhost. Sending a credential without
TLS is a configuration error rather than something to warn about and do
anyway.

`eventium_client_is_authenticated` reports whether a credential is
*configured*, not whether it is *accepted*. Only a request establishes that —
`eventium_verify_credential` is the cheap one, and it sets `*accepted` to
false only for a genuine 401. Any other failure returns non-OK, because "the
gateway is down" and "your key is wrong" are different answers, and collapsing
them is how a service tells someone to rotate a key that was fine.

## Errors

`eventium_status` says how to branch; `eventium_error_t` says what happened.

The gateway speaks three error dialects and documents one. The contract
describes `eventium.error.v1`; the credential layer answers before any handler
runs with a flat `{"error": "..."}` — every 401 looks like this — and an
unrouted path returns the framework's `{"code": 405, "message": "..."}`. All
three are normalised here, so an auth failure is not reported as "unknown
error".

`eventium_error_retryable` tells you whether to retry.
`eventium_error_retryable_stated` tells you whether the *server* said so or
whether this library inferred it from the status — worth distinguishing before
you build a retry policy on it.

## Timeouts and retries

Separate connect, request and stream timeouts, because a streamed turn is
legitimately long while a connect that takes that long is broken.

A failed request is retried with exponential backoff and jitter, honouring
`Retry-After`. A **non-idempotent** request without an idempotency key is not
replayed on a transient failure unless the server itself said
`retryable: true`: it may already have been applied, and a silent duplicate is
worse than a visible error. Set `eventium_request_set_idempotency_key` to opt
a write into retrying.

## Streaming chat

`/api/chat/stream` is NDJSON, not SSE, and it carries failures *inside* a 200:
the status is sent before the first token exists. A client that checks only
the HTTP status reports a failed turn as a success with no content.

`eventium_stream_next` returns `EVENTIUM_ERR_STREAM` for an in-stream `error`
event, for events out of sequence, and for a stream that ended without its
terminal `done`. After a clean loop, `eventium_stream_completed` is what
separates "the turn finished" from "the connection stopped" — see
`examples/chat_stream.c`.

`eventium_stream_last_event_id` gives you the value to pass back as
`last_event_id`, which **resumes** a turn rather than re-running it.

## Threading

A `eventium_client_t` is safe to share across threads. A
`eventium_request_t`, `eventium_stream_t`, `eventium_json_t` or
`eventium_error_t` is not — give each thread its own.

`eventium_global_init` must be called once, from one thread, before the first
client, and `eventium_global_cleanup` once after the last one is freed. That
is libcurl's requirement, surfaced rather than hidden.

`eventium_stream_cancel` is the exception: it is safe from another thread, and
makes the in-flight `eventium_stream_next` return `EVENTIUM_ERR_CANCELLED`.

## Logging and secrets

`eventium_config_set_logger` takes a callback. At `EVENTIUM_LOG_DEBUG` a
request logs as:

```
eventium request method=GET url=https://api.eventium.ai/api/health \
    credential=X-Api-Key:evk_...[redacted, len=21] body_bytes=0
```

**No header value is ever logged**, secret or not. That is deliberately
stronger than redacting a list of known-secret header names: a header this
library has never heard of still cannot leak through the log, and
`tests/test_security.c` asserts both the secret and the non-secret case, so
starting to log header values would fail there rather than ship.

**Body content is never logged** — only `body_bytes`, its length.

**The URL is logged in full.** Nothing this library sends puts a credential
there, but if you add one as a query parameter it will appear in the log.
Don't.

The secret returned by `eventium_api_keys_create` is returned once and never
again; store it before freeing the response.

## Contract pinning

The pinned OpenAPI document is compiled into the library, so
`eventium_contract_version` and `eventium_contract_json` need no file or
network access. Building this SDK does not require Python:
`src/generated/contract.c` is committed on purpose, and the
`eventium-regenerate-contract` target rebuilds it when the pin changes.

`tests/test_contract.c` checks the embedded document against the public
accessors, every path in the dispatch table, and — the part that matters —
derives the set of collection keys **from the contract** rather than trusting
a hand-kept list. That guard exists because of SDK-DEFECT-01, where
`api_keys.list()` returned an empty collection from a perfectly good response
in all four official SDKs, and every test agreed, because every fixture had
been written from the code instead of from the contract.

## Building and testing

```bash
cmake -S . -B build -DEVENTIUM_SANITIZE=address,undefined
cmake --build build
cd build && ctest --output-on-failure
```

The suite builds a real HTTP server on a real loopback port and talks to it
through the same libcurl path used in production, because a stubbed transport
would test the stub.

**On WSL with `networkingMode=mirrored`, that loopback does not work** — all
of `127.0.0.0/8` is handed to the Windows host, so a listener inside WSL is
never reached and every network test fails as a timeout. Use the container,
which has its own network namespace and needs no override and no relaxed
security control:

```bash
docker build -t eventium-sdk-c-build tests/docker
docker run --rm -v "$PWD:/src:ro" eventium-sdk-c-build /src/tests/docker/run-tests.sh
```

Set `EV_SAN=1` in that container to add AddressSanitizer and
UndefinedBehaviorSanitizer.

The ABI is checked separately, because `C_VISIBILITY_PRESET hidden` is a
declaration and not a proof:

```bash
scripts/check-abi.sh build/libeventium.so     # 105 declared, 105 exported
scripts/check-abi.sh --self-test              # watch the guard fire
```

A leaked internal symbol becomes a compatibility obligation the moment
anyone links against it, so the comparison runs in both directions and
refuses an extraction that found almost nothing.

## Examples

| File | Shows |
|---|---|
| [`examples/health.c`](examples/health.c) | The smallest complete program; no credential required |
| [`examples/api_keys.c`](examples/api_keys.c) | Reading a paged collection through `eventium_json_page_items` |
| [`examples/chat_stream.c`](examples/chat_stream.c) | NDJSON streaming, and how a 200 can still be a failed turn |

They link the installed library and include only the public header, so a
missing export fails their build rather than someone else's install.

## Status

**Not published to any package index.** This library builds, installs and
passes its suite, but it has not been released, and no Eventium surface claims
it is available. Version 0.1.0 is pre-release: the ABI is not yet frozen.

## License

Apache-2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE).
