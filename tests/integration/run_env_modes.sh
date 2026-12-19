#!/usr/bin/env bash
# Runs the allocation-relevant slice of the integration suite in the runtime
# modes nothing else covers.
#
# The runtime has three independent switches that change *which* allocator and
# reclaimer path runs, and until now no test in the tree set any of them:
#
#   A_REGIONS=0   deterministic young-generation regions off — pure mark-sweep
#   A_GC=0        collector off entirely (registration becomes a no-op)
#   A_PAR=1       runtime kernel pool serial (no worker threads)
#
# One mode per invocation, so CTest (env-modes-regions0 / env-modes-gc0 /
# env-modes-par1) and CI attribute a failure to the mode that broke it. The
# case list is deliberately small: it is the subset that allocates containers,
# escapes them across frames, or holds objects across a collection. Running the
# whole suite three more times would cost minutes for the same signal.
#
# Usage: tests/integration/run_env_modes.sh <a-binary> [regions0|gc0|par1|all]
set -eu

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
A_BIN="${1:-}"
MODE="${2:-all}"
if [[ -z "$A_BIN" ]]; then
  echo "usage: run_env_modes.sh <a-binary> [regions0|gc0|par1|all]" >&2
  exit 2
fi

# One case per behaviour a mode can break, and nothing else: region exit, dict
# growth, dict removal, list views, byte buffers, storage-kind transitions,
# closure envs, fibers and the pool path. Nine cases rather than the whole
# allocation-heavy set keeps each mode near ten seconds serial; every entry
# here is load-bearing for one of those behaviours.
CASES=(
  deterministic_cleanup   # region exit / frame-scoped cleanup
  dict_keys               # dict growth (large stride, mixed key kinds)
  dict_order              # removal-then-reinsert (pairs memmove)
  array_views             # T_VIEW aliasing a list's items buffer
  bytes_value             # owned byte buffers
  elem_mixed_kind_store   # storage-kind transitions on store
  lambda_capture_typed    # closure env holding avals
  async_spawn             # fibers + their stacks as roots
  parfor_sequential       # pool path (serial body)
  matmul_tiled_shapes     # kernel tiling: same digits with the pool at 8/1 threads
)

# Cases that allocate without ever freeing under A_GC=0: skipped there so the
# mode cannot turn into an RSS test.
GC0_SKIP=(async_spawn)

run_mode() {
  local label="$1"
  shift 1
  local failed=0 ran=0
  for case_name in "${CASES[@]}"; do
    if [[ "$label" == "gc0" ]]; then
      local skip=0
      for s in "${GC0_SKIP[@]}"; do [[ "$case_name" == "$s" ]] && skip=1; done
      [[ $skip -eq 1 ]] && continue
    fi
    ran=$((ran + 1))
    # run_tests.sh resolves one case by substring; the case name is unique
    # enough that "dir/name" contains it exactly once.
    if ! env "$@" A_TEST_JOBS="${A_TEST_JOBS:-1}" \
         "$SCRIPT_DIR/run_tests.sh" "$A_BIN" "$case_name" >/dev/null 2>&1; then
      echo "[env-modes:$label] FAIL $case_name (rerun: $* A_TEST_FILTER=$case_name tests/integration/run_tests.sh <a>)" >&2
      env "$@" "$SCRIPT_DIR/run_tests.sh" "$A_BIN" "$case_name" 2>&1 | tail -20 >&2
      failed=$((failed + 1))
    fi
  done
  if [[ $failed -ne 0 ]]; then
    echo "[env-modes:$label] $failed of $ran cases failed" >&2
    return 1
  fi
  echo "[env-modes:$label] $ran cases passed"
}

status=0
if [[ "$MODE" == "all" || "$MODE" == "regions0" ]]; then
  run_mode regions0 A_REGIONS=0 || status=1
fi
if [[ "$MODE" == "all" || "$MODE" == "gc0" ]]; then
  run_mode gc0 A_GC=0 || status=1
fi
if [[ "$MODE" == "all" || "$MODE" == "par1" ]]; then
  run_mode par1 A_PAR=1 || status=1
fi
exit $status
