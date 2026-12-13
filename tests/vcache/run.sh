#!/bin/bash
# tests/vcache/run.sh : unit, adversarial HTTP, concurrency/TOCTOU, and loopback integration tests for src/core/vcache.c
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
B="$ROOT/build"; mkdir -p "$B"
T="$(mktemp -d "${TMPDIR:-/tmp}/vcache.XXXXXX")"
trap 'rm -rf "$T"' EXIT
cc -std=c11 -D_GNU_SOURCE -D_DARWIN_C_SOURCE -DVCACHE_TEST -Wall -Wextra -Werror -Wno-unused-parameter -O2 -g \
  ${SB_ASAN:+-fsanitize=address,undefined -fno-sanitize-recover=all} -I"$ROOT/src" -I"$ROOT/third_party/cjson" -I"$ROOT/tests/profiles/stub" \
  "$ROOT/tests/vcache/test_vcache.c" -lpthread -lm -o "$B/vcache_test"
TMPDIR="$T" VC_TEST_RESERVE_MB="${VC_TEST_RESERVE_MB:-0}" "$B/vcache_test"
