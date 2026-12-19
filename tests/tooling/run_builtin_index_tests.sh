#!/usr/bin/env bash
# Guard for docs/builtins.json: the committed index must match what the
# generator would produce now, and the docs must cover the builtin surface.
#
#  1. --check     the committed file is what the generator produces right now
#  2. --coverage  no orphaned doc entry, no documented arity that contradicts
#                 the runtime, and no undocumented name that is not already in
#                 tooling/gen/builtin_docs_baseline.json
#
# Usage: tests/tooling/run_builtin_index_tests.sh [path-to-a-binary]
set -eu

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
A_BIN="${1:-$ROOT_DIR/build/a}"
if [[ "$A_BIN" != /* ]]; then
  A_BIN="$(cd "$(dirname "$A_BIN")" 2>/dev/null && pwd)/$(basename "$A_BIN")"
fi
if [[ ! -x "$A_BIN" ]]; then
  echo "error: A binary not found at '$A_BIN'" >&2
  echo "build the compiler first (tooling/build/build.sh or cmake --build build)" >&2
  exit 1
fi

GEN="$ROOT_DIR/tooling/gen/gen_builtin_index.py"

python3 "$GEN" --check
python3 "$GEN" --coverage

echo "OK: docs/builtins.json is current and the docs cover the builtin surface"
