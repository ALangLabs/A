#!/usr/bin/env bash
# C ABI (`extern fn`) integration test.
#
# `a` links every program against its staged libaruntime.a and nothing else, so
# a C companion is linked by adding its object to a *copy* of that archive and
# pointing the driver at the copy (A_RUNTIME_C selects the runtime dir). No
# `a` flag has to change for this to work, and the compiler is never bypassed:
# the A side compiles the extern declarations and calls to real llvm.func /
# llvm.call ops exactly as a plain build does.
#
# usage: run_cabi_test.sh <path-to-a> [workdir]
set -u

A_BIN="${1:?usage: run_cabi_test.sh <path-to-a> [workdir]}"
A_BIN="$(cd "$(dirname "$A_BIN")" && pwd)/$(basename "$A_BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="${HERE}/extern_c.astra"
CC="${A_LLVM_CC:-$(command -v clang || command -v cc)}"

WORK="${2:-$(mktemp -d)}"
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

# The staged runtime the compiler would use, so the copy matches this build.
RUNTIME_DIR=""
for cand in "$(dirname "$A_BIN")/astralib" "$(dirname "$A_BIN")/../astralib" \
            "${A_RUNTIME_C:-/nonexistent}"; do
  if [ -f "$cand/libaruntime.a" ]; then RUNTIME_DIR="$cand"; break; fi
done
if [ -z "${RUNTIME_DIR}" ]; then
  echo "c-abi: could not locate the staged libaruntime.a next to $A_BIN" >&2
  exit 1
fi

cp -R "${RUNTIME_DIR}" "${WORK}/stage"
"$CC" -O1 -c "${HERE}/companion.c" -o "${WORK}/companion.o" || exit 1
"${AR:-ar}" r "${WORK}/stage/libaruntime.a" "${WORK}/companion.o" || exit 1

# A_NO_CACHE: the copy of the runtime archive is not part of the cache key.
out="$(A_NO_CACHE=1 A_RUNTIME_C="${WORK}/stage/a_runtime.c" "$A_BIN" run "${SRC}" 2>&1)"
status=$?
if [ $status -ne 0 ]; then
  echo "c-abi: program failed (exit ${status}):" >&2
  echo "${out}" >&2
  exit 1
fi

expected="$(cat "${HERE}/extern_c.out")"
if [ "${out}" != "${expected}" ]; then
  echo "c-abi: output mismatch" >&2
  diff <(echo "${expected}") <(echo "${out}") >&2
  exit 1
fi
echo "c-abi: ok"
