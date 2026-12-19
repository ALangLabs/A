#!/usr/bin/env bash
# Golden tests for the A language compiler.
#
# Layout:
#   tests/integration/cases/**/*.astra    one case per feature; may live in
#                                       subdirectories (e.g. errors/, stdlib/)
#   tests/integration/cases/**/lib/     imported fixtures; never run directly
#   <path>/<name>.out                   expected stdout for a `run` case
#   <path>/<name>.err                   expected stderr substrings (one per line)
#   <path>/<name>.exit                  expected numeric exit code
#   <path>/<name>.in                    stdin fed to the program
#   <path>/<name>.flags                 command/flags, e.g. "check" or "test"
#   <path>/<name>.timeout               seconds after which the case is killed
#                                       (a case that hangs then fails instead of
#                                       stalling the whole suite; needs `timeout`)
#
# Usage: tests/integration/run_tests.sh [path-to-a-binary] [name-filter]
#   name-filter (or A_TEST_FILTER) keeps only cases whose "dir/name" contains
#   the substring — use it to run just the cases your change can affect
#   instead of the whole suite.
set -eu

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
CASES_DIR="$SCRIPT_DIR/cases"
A_BIN="${1:-$ROOT_DIR/build/a}"
if [[ "$A_BIN" != /* ]]; then
  A_BIN="$(cd "$(dirname "$A_BIN")" 2>/dev/null && pwd)/$(basename "$A_BIN")"
fi
if [[ ! -x "$A_BIN" ]]; then
  echo "error: A binary not found at '$A_BIN'" >&2
  echo "build the compiler first (tooling/build/build.sh or cmake --build build)" >&2
  exit 1
fi

# Ensure the repo stdlib is found regardless of cwd (v2 module loader can pick
# a nearer test fixture `stdlib/` directory when run from case subdirs).
if [[ -z "${A_STDLIB:-}" && -d "$ROOT_DIR/stdlib" ]]; then
  export A_STDLIB="$ROOT_DIR/stdlib"
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

# Cases are independent (each runs inside its own directory, and none writes a
# fixed shared path), so they run concurrently: the suite is dominated by
# compile time, and this is a ~1s-per-case workload. Set A_TEST_JOBS=1 for
# serial output, or A_TEST_JOBS=<n> to pin the worker count.
if [[ -z "${A_TEST_JOBS:-}" ]]; then
  A_TEST_JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || nproc 2>/dev/null || echo 1)"
fi
[[ "$A_TEST_JOBS" =~ ^[0-9]+$ ]] || A_TEST_JOBS=1
[[ "$A_TEST_JOBS" -lt 1 ]] && A_TEST_JOBS=1
REPORT_DIR="$TMP_DIR/report"
mkdir -p "$REPORT_DIR"
CASE_LIST="$TMP_DIR/cases.txt"

passed=0
failed=0

run_case() {
  local source="$1"
  local case_dir base name command stdout_file stderr_file stdin_file
  local expected expected_err exit_file expected_exit actual_exit rc

  case_dir="$(dirname "$source")"
  base="$(basename "$source" .astra)"
  name="${case_dir#$CASES_DIR/}/$base"
  name="${name#./}"
  local slug="${name//\//__}"
  REPORT_FILE="$REPORT_DIR/$slug.log"
  : > "$REPORT_FILE"
  stdout_file="$TMP_DIR/${name//\//__}.stdout"
  stderr_file="$TMP_DIR/${name//\//__}.stderr"
  expected="$case_dir/$base.out"
  expected_err="$case_dir/$base.err"
  exit_file="$case_dir/$base.exit"
  stdin_file="$case_dir/$base.in"

  command="run"
  local flags_file="$case_dir/$base.flags"
  if [[ -f "$flags_file" ]]; then
    command="$(tr -d '\r\n' < "$flags_file")"
  fi
  if [[ ! -f "$stdin_file" ]]; then
    stdin_file="/dev/null"
  fi

  local timeout_args=()
  local timeout_file="$case_dir/$base.timeout"
  if [[ -f "$timeout_file" ]]; then
    local secs
    secs="$(tr -d '[:space:]' < "$timeout_file")"
    # A hanging case must fail, not stall the suite; macOS ships no `timeout`.
    if [[ "$secs" =~ ^[0-9]+$ ]] && command -v timeout >/dev/null 2>&1; then
      timeout_args=(timeout "$secs")
    fi
  fi

  rc=0
  # shellcheck disable=SC2086
  (cd "$case_dir" && ${timeout_args[@]+"${timeout_args[@]}"} "$A_BIN" $command "$source" <"$stdin_file") \
    >"$stdout_file" 2>"$stderr_file" || rc=$?

  expected_exit=0
  if [[ -f "$exit_file" ]]; then
    expected_exit="$(tr -d '[:space:]' < "$exit_file")"
  fi
  actual_exit="$rc"

  local ok=1
  if [[ "$actual_exit" -ne "$expected_exit" ]]; then
    echo "FAIL $name" >>"$REPORT_FILE"
    echo "  - exit code: expected $expected_exit, got $actual_exit" >>"$REPORT_FILE"
    ok=0
  fi
  if [[ -f "$expected" ]]; then
    if ! diff -u "$expected" "$stdout_file" >/dev/null; then
      [[ "$ok" -eq 1 ]] && echo "FAIL $name" >>"$REPORT_FILE"
      echo "  - stdout mismatch" >>"$REPORT_FILE"
      { diff -u "$expected" "$stdout_file" | sed 's/^/  /' || true; } >>"$REPORT_FILE"
      ok=0
    fi
  fi
  if [[ -f "$expected_err" ]]; then
    while IFS= read -r line || [[ -n "$line" ]]; do
      [[ -z "$line" ]] && continue
      if ! grep -Fq -- "$line" "$stderr_file"; then
        [[ "$ok" -eq 1 ]] && echo "FAIL $name" >>"$REPORT_FILE"
        echo "  - missing expected stderr: $line" >>"$REPORT_FILE"
        ok=0
      fi
    done < "$expected_err"
  fi

  if [[ "$ok" -eq 1 ]]; then
    :
  elif [[ -s "$stderr_file" ]]; then
    echo "  stderr|" >>"$REPORT_FILE"
    sed 's/^/  /' "$stderr_file" >>"$REPORT_FILE"
  fi
  echo "$ok" > "$REPORT_DIR/$slug.status"
}

# Discover every case, excluding library fixtures in `lib/` directories.
CASE_FILTER="${2:-${A_TEST_FILTER:-}}"
find "$CASES_DIR" -name '*.astra' -not -path '*/lib/*' | sort |
  { if [[ -n "$CASE_FILTER" ]]; then grep -F -- "$CASE_FILTER" || true; else cat; fi; } > "$CASE_LIST"
if [[ ! -s "$CASE_LIST" ]]; then
  echo "error: no case matches filter '$CASE_FILTER'" >&2
  exit 1
fi
export -f run_case
export A_BIN CASES_DIR TMP_DIR REPORT_DIR
xargs -r -P "$A_TEST_JOBS" -d '\n' -I{} bash -c 'run_case "$@"' _ {} < "$CASE_LIST"

# Print the per-case reports in discovery order, then tot up. Doing this after
# the workers finish keeps the output identical to the serial run's.
while IFS= read -r source; do
  case_dir="$(dirname "$source")"
  base="$(basename "$source" .astra)"
  name="${case_dir#$CASES_DIR/}/$base"
  name="${name#./}"
  slug="${name//\//__}"
  [[ -s "$REPORT_DIR/$slug.log" ]] && cat "$REPORT_DIR/$slug.log"
  case "$(cat "$REPORT_DIR/$slug.status" 2>/dev/null || echo 0)" in
    1) passed=$((passed + 1)) ;;
    *)
      failed=$((failed + 1))
      # A recorded failure already printed its report above; only flag a case
      # whose worker died without writing a verdict.
      [[ -f "$REPORT_DIR/$slug.status" ]] || echo "FAIL $name (no result recorded)"
      ;;
  esac
done < "$CASE_LIST"

echo
echo "passed: $passed, failed: $failed"
if [[ "$failed" -ne 0 ]]; then
  exit 1
fi
