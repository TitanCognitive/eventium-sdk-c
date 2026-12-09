#!/usr/bin/env bash
# Compile the SDK and run the test suite. Executed INSIDE the container built
# from the Dockerfile beside this file.
#
# Copyright 2026 Titan Virtual Corp.
# SPDX-License-Identifier: Apache-2.0
#
# Usage (from the container):   /src/tests/docker/run-tests.sh [test_name ...]
#   EV_SAN=1   build with -fsanitize=address,undefined
#
# The source is mounted read-only at /src; every artefact lands in /build.

set -uo pipefail

SRC=/src
OUT=/build/objs
mkdir -p "$OUT"

FLAGS=(
  -std=c11 -Wall -Wextra -Werror -Wpedantic
  -Wshadow -Wconversion -Wsign-conversion -Wstrict-prototypes
  -Wmissing-prototypes -Wpointer-arith -Wwrite-strings -Wcast-qual
  -g -I"$SRC/include" -I"$SRC/src" -I"$SRC/tests/support"
)
LINK=(-lcurl -lpthread)

if [ "${EV_SAN:-0}" = "1" ]; then
  FLAGS+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
  LINK=(-fsanitize=address,undefined "${LINK[@]}")
  echo "### sanitizers: address,undefined"
fi

echo "### $(gcc --version | head -1)"
echo "### $(curl-config --version 2>/dev/null || echo 'libcurl version unknown')"

LIB_SOURCES=(
  src/util.c src/json.c src/error.c src/config.c src/client.c
  src/stream.c src/operations.c src/generated/contract.c
)

objects=()
for src in "${LIB_SOURCES[@]}" tests/support/mock_gateway.c; do
  obj="$OUT/$(printf '%s' "$src" | tr '/' '_').o"
  if ! gcc "${FLAGS[@]}" -c "$SRC/$src" -o "$obj"; then
    echo "COMPILE FAILED: $src"
    exit 1
  fi
  objects+=("$obj")
done
echo "### compiled ${#objects[@]} translation units with no warnings"

# Default to every test file present, so a new one cannot be forgotten.
if [ "$#" -gt 0 ]; then
  names=("$@")
else
  names=()
  for file in "$SRC"/tests/test_*.c; do
    names+=("$(basename "$file" .c)")
  done
fi

status=0
for name in "${names[@]}"; do
  echo
  echo "=== $name ==="
  if ! gcc "${FLAGS[@]}" "$SRC/tests/$name.c" "${objects[@]}" "${LINK[@]}" \
          -o "/build/$name"; then
    echo "LINK FAILED: tests/$name.c"
    status=1
    continue
  fi
  if ! "/build/$name"; then
    status=1
  fi
done

echo
if [ $status -eq 0 ]; then
  echo "### ALL TESTS PASSED"
else
  echo "### TESTS FAILED"
fi
exit $status
