#!/usr/bin/env bash
# Runnable per-package stdlib selftests.
#
# Every `stdlib/std/<pkg>/selftest.astra` is a standalone program that prints
# "<pkg> selftest ok" and exits 0 when the package behaves. They are pure A
# (no fixtures), so each one is just `a run` in its package directory.
#
# Usage: tests/stdlib/run_selftests.sh [path-to-a-binary] [name-filter]
#   name-filter (or A_TEST_FILTER) keeps only packages whose name contains the
#   substring. A_TEST_JOBS pins the worker count (default: all cores);
#   A_TEST_JOBS=1 runs serially with interleaved output.
set -eu

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
STDLIB_DIR="$ROOT_DIR/stdlib/std"
A_BIN="${1:-$ROOT_DIR/build/a}"
if [[ "$A_BIN" != /* ]]; then
  A_BIN="$(cd "$(dirname "$A_BIN")" 2>/dev/null && pwd)/$(basename "$A_BIN")"
fi
if [[ ! -x "$A_BIN" ]]; then
  echo "error: A binary not found at '$A_BIN'" >&2
  echo "build the compiler first (tooling/build/build.sh or cmake --build build)" >&2
  exit 1
fi

# Keep stdlib resolution pinned to the repo tree even when a case runs inside
# a package directory.
if [[ -z "${A_STDLIB:-}" && -d "$ROOT_DIR/stdlib" ]]; then
  export A_STDLIB="$ROOT_DIR/stdlib"
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
REPORT_DIR="$TMP_DIR/report"
mkdir -p "$REPORT_DIR"
CASE_LIST="$TMP_DIR/cases.txt"

if [[ -z "${A_TEST_JOBS:-}" ]]; then
  A_TEST_JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || nproc 2>/dev/null || echo 1)"
fi
[[ "$A_TEST_JOBS" =~ ^[0-9]+$ ]] || A_TEST_JOBS=1
[[ "$A_TEST_JOBS" -lt 1 ]] && A_TEST_JOBS=1

passed=0
failed=0

run_case() {
  local source="$1"
  local dir pkg report log rc
  source="${source%/selftest.astra}"
  dir="$source"
  pkg="$(basename "$dir")"
  report="$REPORT_DIR/$pkg.log"
  log="$TMP_DIR/$pkg.out"
  : > "$report"

  rc=0
  (cd "$dir" && "$A_BIN" run selftest.astra </dev/null) >"$log" 2>&1 || rc=$?

  if [[ "$rc" -ne 0 ]]; then
    echo "FAIL $pkg (exit $rc)" >>"$report"
    sed 's/^/  /' "$log" >>"$report"
    echo 0 >"$REPORT_DIR/$pkg.status"
  else
    echo 1 >"$REPORT_DIR/$pkg.status"
  fi
}

CASE_FILTER="${2:-${A_TEST_FILTER:-}}"
find "$STDLIB_DIR" -maxdepth 2 -name 'selftest.astra' | sort |
  { if [[ -n "$CASE_FILTER" ]]; then grep -F -- "$CASE_FILTER" || true; else cat; fi; } > "$CASE_LIST"
if [[ ! -s "$CASE_LIST" ]]; then
  echo "error: no selftest matches filter '$CASE_FILTER'" >&2
  exit 1
fi

export -f run_case
export A_BIN TMP_DIR REPORT_DIR
xargs -r -P "$A_TEST_JOBS" -d '\n' -I{} bash -c 'run_case "$@"' _ {} < "$CASE_LIST"

while IFS= read -r source; do
  pkg="$(basename "$(dirname "$source")")"
  [[ -s "$REPORT_DIR/$pkg.log" ]] && cat "$REPORT_DIR/$pkg.log"
  case "$(cat "$REPORT_DIR/$pkg.status" 2>/dev/null || echo 0)" in
    1) passed=$((passed + 1)) ;;
    *) failed=$((failed + 1)) ;;
  esac
done < "$CASE_LIST"

echo
echo "passed: $passed, failed: $failed"
if [[ "$failed" -ne 0 ]]; then
  exit 1
fi
