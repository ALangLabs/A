#!/usr/bin/env bash
# Proves that libaruntime.a is sanitizer-instrumented.
#
# The probe (tests/integration/sanitizer_probe.c) calls a runtime entry point
# that writes one byte past a runtime allocation. The write happens *inside*
# libaruntime.a, so an AddressSanitizer report is the only way that run can
# fail — if the runtime escaped instrumentation the probe exits 0 and this
# script fails loudly. That is exactly the gap this test exists for: before it,
# the CI `sanitizers` job passed -fsanitize=… through CMAKE_CXX_FLAGS only and
# the C runtime was compiled with a bare `-O3 -w …`.
#
# Usage: tests/integration/run_sanitizer_probe.sh [build-dir]   (default: build/)
#   Expects <build-dir>/astralib/{libaruntime.a,sanitize.flags}.
set -eu

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${1:-$ROOT_DIR/build}"
case "$BUILD_DIR" in
  /*) ;;
  *) BUILD_DIR="$ROOT_DIR/$BUILD_DIR" ;;
esac

LIB="$BUILD_DIR/astralib/libaruntime.a"
FLAGS_FILE="$BUILD_DIR/astralib/sanitize.flags"
if [[ ! -f "$LIB" ]]; then
  echo "error: $LIB not found (build the toolchain first)" >&2
  exit 1
fi
if [[ ! -f "$FLAGS_FILE" ]]; then
  echo "error: $FLAGS_FILE not found — this build's runtime is not instrumented." >&2
  echo "       Configure with -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer'." >&2
  exit 1
fi

SAN_FLAGS="$(tr -d '\n' < "$FLAGS_FILE")"
CC="${CC:-$(command -v clang || command -v clang-18 || command -v cc)}"
[ -n "$CC" ] || { echo "error: no C compiler found (set CC)" >&2; exit 1; }

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
PROBE="$TMP_DIR/sanitizer_probe"
LOG="$TMP_DIR/probe.err"

# shellcheck disable=SC2086  # $SAN_FLAGS is a flag list on purpose
"$CC" $SAN_FLAGS -o "$PROBE" "$SCRIPT_DIR/sanitizer_probe.c" "$LIB" \
      -lm -lpthread -ldl 2>"$LOG" || {
  echo "error: probe failed to build/link:" >&2
  cat "$LOG" >&2
  exit 1
}

set +e
"$PROBE" >/dev/null 2>"$LOG"
status=$?
set -e

if [[ $status -eq 0 ]]; then
  echo "error: sanitizer runtime probe exited 0 — libaruntime.a is NOT instrumented." >&2
  echo "       The out-of-bounds write inside the runtime went unreported." >&2
  exit 1
fi
if ! grep -q "AddressSanitizer" "$LOG"; then
  echo "error: probe failed (exit $status) without an AddressSanitizer report:" >&2
  cat "$LOG" >&2
  exit 1
fi
echo "sanitizer runtime probe: libaruntime.a is instrumented (exit $status, ASan reported)"
