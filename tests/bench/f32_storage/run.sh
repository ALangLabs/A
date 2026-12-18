#!/usr/bin/env bash
# Resident-memory and wall-time comparison: 20M-element fp32 vs fp64 lists.
#
#   tests/bench/f32_storage/run.sh [path-to-a-binary]
#
# Reports the peak RSS (/usr/bin/time's %M, KiB) and the elapsed wall time of
# the whole process. RSS is the number that matters for model weights: an
# fp32 tensor of N elements costs 4N bytes of element storage instead of 8N,
# so a 20M-parameter layer of weights drops from 160 MB to 80 MB.
#
# Both programs build the list with `.append` (the streaming path a weight
# loader uses) and never print it, so no aval materialization inflates the
# measurement.
set -eu

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"
A_BIN="${1:-$ROOT_DIR/build/a}"
OUT_DIR="$(mktemp -d)"
trap 'rm -rf "$OUT_DIR"' EXIT

run_one() {
  local src="$1" label="$2"
  local exe="$OUT_DIR/${label}"
  "$A_BIN" build "$SCRIPT_DIR/$src" -o "$exe" > /dev/null
  local stats
  stats="$(/usr/bin/time -f '%e %M' "$exe" 2>&1)"
  tail -n 1 <<< "$stats" > /dev/null # keep the program output visible
  grep -E '^(f32|f64) ' <<< "$stats" || true
  local rss_kb
  rss_kb="$(grep -E '^[0-9]+\.[0-9]+ [0-9]+$' <<< "$stats" | tail -n 1 | awk '{print $2}')"
  local wall
  wall="$(grep -E '^[0-9]+\.[0-9]+ [0-9]+$' <<< "$stats" | tail -n 1 | awk '{print $1}')"
  printf '%-4s  wall=%6ss  rss=%7.1f MB\n' "$label" "$wall" "$(awk -v k="$rss_kb" 'BEGIN {print k/1024}')"
}

run_one bench_f64.astra f64
run_one bench_f32.astra f32
