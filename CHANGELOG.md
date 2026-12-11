# Changelog

All notable changes to the `eventium` C library.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/).

## [Unreleased]

Nothing yet.

## [0.1.7] - 2026-12-11

Three operations the contract publishes had no named path in this SDK.

### Added - `devAgentModels`, `devAgentTurn`, `developerMcpTestCatalog`

The path table carried 27 of the 30 entries the other SDKs name. All three absent
keys are published by the contract this library embeds (`2026-12-10.1`, 37 paths):

```
devAgentModels           GET   /api/dev/agent/models
devAgentTurn             POST  /api/dev/agent/turn
developerMcpTestCatalog  GET   /api/developer/mcp-test/catalog
```

Nothing became unreachable while they were missing -- a caller could pass the path
string to `ev_fill_path` directly -- so this is completeness rather than a defect
repair. Found by independent certification reading the DISTRIBUTED tag tarball.

Verified in this repository's own test container: `ALL TESTS PASSED`, including
`test_contract`, which asserts every table entry is present in the embedded contract
and would therefore have failed had any of the three paths been absent or misspelled.
`ev_path_count` is `sizeof`-derived, so no count needed updating.

The table was also compared entry by entry against the **published PyPI `eventium`
0.1.5 wheel**, mapping this SDK's camelCase names onto Python's snake_case: 30 vs 30,
zero missing, zero extra, zero path-value disagreements.

**This SDK has no cross-language parity test**, unlike swift, go and php. That is why
the divergence persisted here with nothing reporting it: swift and go each HAD a test
that detected it and skipped by default, which is a weak guard; C had no guard at all.
Worth stating rather than leaving as an absence nobody wrote down.

### A note on measuring this table from outside

The embedded contract is a **hex byte array** in `src/generated/contract.c`, not string
literals, so a text search for a path finds nothing and reports zero. That zero means
"wrong instrument", not "absent" -- the array has to be decoded first. It decodes to
73,014 bytes, version `2026-12-10.1`, 37 paths, all three of the above present.

## [0.1.6] - 2026-12-11

Contract version `2026-12-10.1`, embedded unchanged — this release does not
re-pin the contract and does not regenerate `src/generated/contract.c`.

### Fixed — a successful thread create returned no id, and nothing failed

Read first, because it is the one a caller hits silently. `POST
/api/chat/threads` answers with an **envelope**:

```json
{"schema_version": "1.0", "thread": {"...": "...", "id": "<uuid>"}}
```

The published contract declares **no schema** for that 201 — only the
description `ThreadV1` — so the document cannot settle the shape, and reading
`"id"` off the outer object looks entirely reasonable. It yields nothing. Two
official SDKs did exactly that and handed back a null id from every successful
create; nothing threw, so nothing reported it, and their fixtures returned the
id flat so no test saw it either.

This library hands back the whole decoded document, so it never had the defect
— but it offered no correct way to read the id, and every example that tried
would have hit the same wall. **New: `eventium_chat_thread_id`**, which accepts
the envelope and the flat shape both. Use it instead of
`eventium_json_get(response, "id")`.

### Fixed — both chat operations were unusable, and the test suite certified them

Measured against the deployed service, not reasoned about:

```
POST /api/chat/threads  no Idempotency-Key -> 422 VALIDATION_FAILED,
                                             details.field = "Idempotency-Key"
                        with the header    -> 201, thread created
POST /api/chat/stream   {"message": "<str>"} -> 422 "message must be an object."
```

- **`Idempotency-Key` is now sent on every unsafe method**, not only on the
  five operations the contract names. The contract understates the
  requirement: the gateway's `IdempotencyService.claim` takes `required=True`
  by default and is called from about fifty non-test sites, exactly one of
  which opts out — so a client conforming perfectly to the published document
  would still omit the header on roughly twenty-five enforced paths, and would
  break again the day a twenty-sixth appeared. It is set in the transport
  beside the credential, so one change covers every operation. Safe methods
  (`GET`, `HEAD`, `OPTIONS`) get none.
- **One key per logical call**, minted outside the retry loop and re-sent
  across this library's own retries, so a retried write is deduplicated by the
  gateway rather than applied twice.
- **A minted key does NOT change retry eligibility**, which is the regression
  this change came closest to introducing. `ev_should_retry_status` returns
  true when a key is present; feeding it the *effective* key would have begun
  auto-retrying POSTs on every path, including those where there is no
  evidence of a claim to deduplicate against — a replay there is a genuine
  duplicate write. Only a **caller-supplied** key makes an unsafe method
  retryable, and the minted value is a separate argument so that wiring the
  two together is not something a reader can do by accident. **The observable
  retry behaviour of this library is unchanged by this release.**
- **`eventium_chat_stream` now builds the body the operation requires**:
  `schema_version`, `thread_id`, `client_request_id` (top level, not inside
  `message`), `message` as an **object** whose `id` is a UUID, and `mode`.
  `message.id` is required by the server and is not surfaced at the top level
  of the published schema, so a reader of the contract alone would not know to
  send it.

### Changed — one behavioural change, in a call that could not work

- **`thread_id` is REQUIRED on `eventium_chat_stream`.** It was optional, which
  made the one-argument form printed in this library's own README construct a
  request that cannot succeed. A missing `thread_id` is now
  `EVENTIUM_ERR_INVALID_ARGUMENT` naming it, before a request is spent.
- `mode` on a stream is validated against `auto`/`write`/`rule` — a
  **different** closed set from thread creation's `single`/`multi`. Sending a
  thread mode to a stream is a 422, so it is refused locally. It is optional
  server-side and defaults to `auto`, so a supplied value is validated and one
  is never demanded.

### Added

- `eventium_chat_stream_ex` — `mode`, `client_request_id`, `message_id`,
  `context_json`, `rule_json` and a caller `Idempotency-Key`.
- `eventium_chat_thread_create_ex`, `eventium_workspace_select_agent_ex`,
  `eventium_workspace_select_memory_ex` — each taking a caller
  `Idempotency-Key`. The existing functions delegate with `NULL`, so **no
  signature changed**: `scripts/check-abi.sh` reads 110 declared == 110
  exported, up from 105, with nothing removed.
- **`CMakeLists.txt` now asserts at configure time that `project(VERSION)` and
  `EVENTIUM_VERSION_STRING` agree**, and refuses when the macro cannot be read
  at all.

  This is the follow-up v0.1.5 named for itself. That release fixed
  `EVENTIUM_VERSION_STRING` and added
  `test_the_version_the_package_states_about_itself_is_consistent`, while
  stating its own limit: the test "catches a *partial* bump, not 'nobody
  bumped anything', because the git tag and this file are outside the
  translation unit."

  **The gap was wider than that sentence.** `project(VERSION)` is also outside
  the translation unit, and it was left at `0.1.0` — so **published v0.1.5
  builds `libeventium.so.0.1.0` while `eventium_version()` reports `0.1.5`**,
  and the in-TU test cannot see it, because every value it compares is a
  header macro. A configure-time check is the layer that can, which is why
  this is a build change rather than another test. Verified against both
  failure shapes: a deliberate mismatch, and the macro removed entirely.

### Fixed — the test harness, which is why this shipped five times

- **The mock gateway now refuses a non-conforming request exactly as
  production does** (422, `VALIDATION_FAILED`, the field named in `details`).
  It previously read a request, recorded it, and returned whatever the test had
  queued — without looking at a method, a path or a header. A mock that does
  not enforce the contract's required parameters certifies conformance it never
  tested, which is worse than having no mock, because it produces evidence.
- Two rules, because one is not enough. The required-header set is **derived
  from the embedded contract by resolving `$ref`** — every parameter in that
  document is a `$ref`, so reading `parameters` inline finds **zero** required
  headers and reports a clean result, and that blindness is the mechanism by
  which this shipped. Separately, every unsafe method must carry a key whatever
  path it is on, which is the rule the contract cannot express.
- `ev_mock_contract_requirement_count` is exposed so a test can assert the
  derived set is **non-empty**. An empty set enforces nothing while still
  reporting success — the same shape as the hand-maintained path count v0.1.5
  replaced with a generated one.
- `tests/test_conformance.c` asserts the wire: all five stream fields,
  `message` as an object with a UUID `id`, the header present, a caller key
  winning over the minted one, a `GET` carrying none, the thread mode refused,
  both workspace selections sent as **POST** (production answers 405 to `PUT`,
  and three of the eleven official SDKs sent `PUT`), and the refusal itself —
  driven over a raw socket, because no request built through the client can be
  missing the header any more, so the refusal branch would otherwise never
  execute in any test.
- **A hazard this fix introduced, found and tested rather than shipped:** a
  caller who sets the header with `eventium_request_add_header` instead of
  `eventium_request_set_idempotency_key` would have received it **twice**, and
  the gateway reads the first — so their deliberate key would have been
  silently overridden by a random one. Unreachable before the header became
  unconditional.
- Verified by re-introducing the defect: **11 checks fail with it and none
  without.** With the guard disabled under the same injection, every
  pre-existing test file returns to **0 failures** — thousands of green checks
  on a request production answers 422 for, which is precisely what shipped.

## [0.1.5] - 2026-12-11

### Fixed

- **The published v0.1.4 artifact failed its own test suite.**
  `tests/test_contract.c` asserted that the embedded contract publishes 34
  paths, while the contract it embeds -- `2026-12-10.1`, re-pinned in v0.1.4 --
  publishes 37. A consumer who ran the test harness that ships inside the
  release saw `### TESTS FAILED` with 1 failure out of 5,501 checks.

  The three version statements beside that check were all correct, because each
  is generated or derived: the document's own `info.version`, the generated
  `ev_contract_version_string`, and the public accessor. The path count was the
  one number a human maintained. It is now generated too --
  `ev_contract_path_count`, emitted by `cmake/generate_contract.py` -- so a
  re-pin cannot leave it behind, and the check compares the document against
  the generated constant rather than against a literal.

- **`EVENTIUM_VERSION_STRING` was `0.1.0` in every release through v0.1.4**, so
  every consumer sent `User-Agent: libeventium/0.1.0` whatever they built, and
  `eventium_version()` confirmed the wrong value to anyone who asked. The three
  numbers this package states about itself -- the git tag, the newest entry in
  this file, and the version macro -- disagreed three ways at v0.1.4
  (`0.1.4` / `0.1.3` / `0.1.0`), and nothing in `tests/` or `CMakeLists.txt`
  mentioned either name, so there was no guard to fail.

### Added

- `test_the_version_the_package_states_about_itself_is_consistent` checks that
  `EVENTIUM_VERSION_STRING` matches the `MAJOR.MINOR.PATCH` macros and that the
  linked library agrees with the headers it was built from.

  **Its limit, stated rather than left implicit:** it catches a *partial* bump,
  not "nobody bumped anything", because the git tag and this file are outside
  the translation unit and this library deliberately reads no files at runtime.
  **Follow-up:** closing that needs the build to pass a source directory into
  the test target, or the generator to emit the newest changelog heading as a
  constant the way it now emits the path count. Either is a build change and is
  deliberately not bundled with a correctness fix.

## [0.1.4] - 2026-12-10

Re-pins the embedded contract to `2026-12-10.1` (file sha256
`dc42aa80c669bffb9e93b1dc91b0b5024a8501d74a937e05f0476114c0161047`, 126,317
bytes, 37 paths / 42 operations) and removes two internal references. That
release of the document scrubs an internal branch name from a schema
description; no path, operation or schema changed.

*(This entry was missing from the file until 0.1.5 and is reconstructed from
the published tag.)*

## [0.1.3] - 2026-12-10

Regenerates the embedded contract to `2026-12-09.3` (file sha256
`74c7a24b4cc2c5a9e5d67db63a3f6bff312a60ba8cfc2f7728e4b6c5c449fc28`, canonical
sha256 `9e54774c31ec4cd95f91c40f9144198da79c4fb3647086365747f78af8d55da7`). The
preceding tag `v0.1.2` carried the superseded `2026-08-11` contract as the hex
byte array in `src/generated/contract.c` — invisible to a text scan, which is
why it outlived the other SDKs' re-pins. The surface is 37 paths / 42 operations.

### Changed

- Embedded contract (and `ev_contract_version_string`) advanced to
  `2026-12-09.3`; the `eventium_contract_version` doc example updated to match.

### Fixed

- SDK-DEFECT-01 for `GET /api/me/capabilities`: `access_overlays` and
  `privileged_grants` are arrays in `CapabilityDocumentV1` and were absent from
  the page reader's key list in `json.c`, so a successful response read as an
  empty collection. Appended (lowest precedence).

## [0.1.0] - 2026-11-12

Initial release. **There is no registry for C**, so there is no package to
publish and no namespace to own — distribution is source plus CMake and
`pkg-config`. That makes this the one SDK in the family whose release is not
gated on a registry decision.

### Added

- A C11 client for every operation in the published Eventium developer
  contract, with the contract pinned at version `2026-08-11` and generated
  into the build.
- **Opaque handle types.** Nothing in the public header exposes a struct
  layout, so adding a field is not an ABI break. Ownership and lifetime rules
  are documented next to each function rather than in a README, because the
  README is not open when someone is reading a signature.
- CMake install and `pkg-config` integration, with `LICENSE` and `NOTICE`
  landing at `share/licenses/eventium/` via `cmake --install` — verified in
  the install tree, not merely configured.
- 5 test translation units and 3 worked examples, all built by CI. The
  examples are compiled rather than quoted, because a snippet nothing builds
  stops compiling the first time an API changes and nobody finds out until a
  developer copies it.
- A **first-party test harness**: no third-party test framework, so unlike
  every other SDK in this family the library pulls in nothing at all for
  testing. libcurl is the only third-party dependency, linked and supplied by
  the consuming system — neither bundled nor modified. On Windows it also
  links the OS components `bcrypt` and `ws2_32`.
- `scripts/check-abi.sh`, which extracts the exported symbol set and fails on
  an unexplained change. It carries `--self-test` covering five cases,
  including **refusing an empty extraction**: a symbol list that came back
  empty would otherwise satisfy a "no new exports" check, and a check that
  passes on nothing is worse than no check.

### Fixed

- **SDK-DEFECT-01.** `src/json.c` resolves the API-keys listing's `keys`
  collection. `eventium_json_page_items()` is also what the C++ facade calls,
  so fixing it here fixed both — the C++ SDK deliberately has no collection
  list of its own, because two implementations of one protocol is where two
  clients drift apart.

### Notes

- MinGW g++ 6.3.0 (2016) is present on the development host and is **not
  usable** for this library. Builds are verified with GCC 13 and CMake 3.28.
  There is no MSVC cross-check yet; that gap is recorded rather than implied
  by the Windows notes above.
- The suite has no `test_stream.c` or `test_operations.c`. Streaming and the
  operation table are exercised through the other units, but not directly,
  and that is a real coverage gap rather than a stylistic choice.
- Consolidated-tree result from the eleven-SDK integration build: see the
  acceptance matrix; this SDK is built and tested with `gcc:13` plus CMake,
  not with the host toolchain.
