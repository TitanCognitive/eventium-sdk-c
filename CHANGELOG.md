# Changelog

All notable changes to the `eventium` C library.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/).

## [Unreleased]

Nothing yet.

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
