#!/usr/bin/env bash
# The shared object must export exactly the set the public header declares.
#
# Copyright 2026 Titan Virtual Corp.
# SPDX-License-Identifier: Apache-2.0
#
# Usage:
#   scripts/check-abi.sh <libeventium.so> [header]
#   scripts/check-abi.sh --self-test
#
# Why this is a file and not six lines inside a CI `run:` block: logic buried
# in a workflow can only ever run in CI, which means its own failure modes
# cannot be exercised, which means nobody ever watches the guard fire. A
# check whose guard has never been seen to fail is a check you are trusting,
# not one you have tested. `--self-test` runs it against four fabricated
# inputs and asserts it rejects each.
#
# Two directions matter:
#   * declared but not exported -- a function someone can call in C that does
#     not exist at link time.
#   * exported but not declared  -- hidden visibility leaked an internal
#     symbol, which becomes a compatibility obligation the moment anyone
#     links against it.

set -uo pipefail

# A floor, not a guess. If the extraction below stops matching the header's
# style it produces an empty list, and comparing two empty lists passes. An
# empty required set is a broken check, not a clean result.
MIN_EXPECTED_SYMBOLS=50

extract_declared() {
    # Every `EVENTIUM_API <type> name(` at the start of a line. Multi-line
    # declarations put the name and `(` on the first line, so one line is
    # enough.
    grep -E '^EVENTIUM_API ' "$1" \
        | sed -E 's/.*[ *]([a-zA-Z_][a-zA-Z_0-9]*)[[:space:]]*\(.*/\1/' \
        | sort -u
}

extract_exported() {
    nm -D --defined-only "$1" | awk '{print $3}' | sort -u
}

compare() {
    local declared_file="$1" exported_file="$2" min="$3"
    local declared_count exported_count
    declared_count=$(wc -l < "$declared_file")
    exported_count=$(wc -l < "$exported_file")

    echo "declared: ${declared_count}   exported: ${exported_count}"

    if [ "$declared_count" -lt "$min" ]; then
        echo "FAIL: only ${declared_count} declarations extracted from the header."
        echo "      The extraction is broken, not the ABI. A comparison that"
        echo "      requires nothing would pass."
        return 1
    fi

    if ! diff -u "$declared_file" "$exported_file"; then
        echo "FAIL: the exported ABI does not match the public header."
        echo "      '-' lines are declared but never exported."
        echo "      '+' lines leaked past C_VISIBILITY_PRESET hidden."
        return 1
    fi

    echo "OK: the exported ABI equals the declared public surface."
    return 0
}

self_test() {
    local work status=0
    work=$(mktemp -d)

    # A realistic baseline: MIN_EXPECTED_SYMBOLS names, identical on both
    # sides.
    seq 1 "$MIN_EXPECTED_SYMBOLS" | sed 's/^/eventium_fn_/' | sort > "$work/base"

    run_case() {
        local name="$1" declared="$2" exported="$3" expect="$4" min="${5:-$MIN_EXPECTED_SYMBOLS}"
        local got
        compare "$declared" "$exported" "$min" > "$work/out" 2>&1
        got=$?
        if [ "$got" -eq "$expect" ]; then
            printf 'ok    %-34s (exit %d)\n' "$name" "$got"
        else
            printf 'FAIL  %-34s (exit %d, wanted %d)\n' "$name" "$got" "$expect"
            sed 's/^/        /' "$work/out"
            status=1
        fi
    }

    # 1. The working direction. If this fails the check is useless the other
    #    way: a guard that never passes gets deleted.
    run_case "matching sets pass" "$work/base" "$work/base" 0

    # 2. The historical failure this job exists for.
    head -n -1 "$work/base" > "$work/missing_export"
    run_case "declared but not exported" "$work/base" "$work/missing_export" 1

    # 3. A leaked internal symbol.
    { cat "$work/base"; echo "ev_internal_helper"; } | sort > "$work/leaked"
    run_case "exported but not declared" "$work/base" "$work/leaked" 1

    # 4. The vacuous case: a broken extraction requires nothing, and two
    #    empty sets are identical. Without the floor this PASSES.
    : > "$work/empty"
    run_case "empty extraction is refused" "$work/empty" "$work/empty" 1

    # 5. The floor must not fire on a legitimately small-but-adequate set.
    run_case "a set at the floor passes" "$work/base" "$work/base" 0 "$MIN_EXPECTED_SYMBOLS"

    rm -rf "$work"
    echo
    if [ "$status" -eq 0 ]; then
        echo "### SELF-TEST PASSED: the guard fires on all three failure shapes"
    else
        echo "### SELF-TEST FAILED"
    fi
    return "$status"
}

main() {
    if [ "${1:-}" = "--self-test" ]; then
        self_test
        return $?
    fi

    local library="${1:-}"
    local header="${2:-}"
    if [ -z "$library" ]; then
        echo "usage: $0 <libeventium.so> [header]   |   $0 --self-test" >&2
        return 2
    fi
    if [ -z "$header" ]; then
        header="$(dirname "$0")/../include/eventium/eventium.h"
    fi
    if [ ! -f "$library" ]; then
        echo "no such library: $library" >&2
        return 2
    fi
    if [ ! -f "$header" ]; then
        echo "no such header: $header" >&2
        return 2
    fi

    # Explicit cleanup rather than `trap ... RETURN`: a RETURN trap set
    # inside a function is still armed when the NEXT function returns, so
    # the self-test's trap fired again here with $work unset. Found by
    # running the script, which is the whole reason it is a script.
    local work status
    work=$(mktemp -d)

    extract_declared "$header" > "$work/declared"
    extract_exported "$library" > "$work/exported"
    compare "$work/declared" "$work/exported" "$MIN_EXPECTED_SYMBOLS"
    status=$?

    rm -rf "$work"
    return "$status"
}

main "$@"
