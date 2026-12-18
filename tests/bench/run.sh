#!/usr/bin/env bash
# Build + run the A-vs-C micro-benchmark suite and print a comparison table.
#
#   tests/bench/run.sh                 # full run
#   BENCH_FILTER=matmul tests/bench/run.sh
#   RUNS=5 tests/bench/run.sh          # process repeats per binary (min taken)
#
# Each program times one kernel region and prints "RESULT <bench> <ms>" plus a
# "CHECK <values>" line; the A and C checksums must agree. The runner runs each
# binary RUNS times and keeps the fastest process, so per-program rep loops are
# not needed (and would be CSE'd away by either compiler).
#
# C is built three ways: -O2, -O3, and -O3 -march=native -ffp-contract=fast
# (the last mirrors the flags A compiles with, for a like-for-like comparison).
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT=$PWD

A_BIN=${A:-$ROOT/build/a}
CLANG=${CLANG:-$(command -v clang || echo /usr/lib/llvm-18/bin/clang)}
OUT=${OUT:-$ROOT/build/bench}
FILTER=${BENCH_FILTER:-}
RUNS=${RUNS:-3}
mkdir -p "$OUT"/a "$OUT"/c2 "$OUT"/c3 "$OUT"/cn "$OUT"/raw

if [ ! -x "$A_BIN" ]; then
    echo "error: $A_BIN not built (cmake --build build -j6)" >&2
    exit 1
fi
if [ ! -x "$CLANG" ]; then
    echo "error: clang not found (set CLANG=/path/to/clang)" >&2
    exit 1
fi

python3 tests/bench/gen_doc.py --out tests/bench/data/doc.json >/dev/null

: > "$OUT/compile_times.txt"
for f in tests/bench/a/*.astra; do
    n=$(basename "$f" .astra)
    [ -n "$FILTER" ] && case "$n" in *"$FILTER"*) ;; *) continue ;; esac
    t0=$(date +%s%N)
    if ! "$A_BIN" build "$f" -o "$OUT/a/$n" >"$OUT/raw/$n.a-build.log" 2>&1; then
        echo "A build failed: $f (see $OUT/raw/$n.a-build.log)" >&2
        continue
    fi
    t1=$(date +%s%N)
    echo "a $n $(( (t1 - t0) / 1000000 ))" >> "$OUT/compile_times.txt"
done

for f in tests/bench/c/*.c; do
    n=$(basename "$f" .c)
    [ -n "$FILTER" ] && case "$n" in *"$FILTER"*) ;; *) continue ;; esac
    t0=$(date +%s%N)
    "$CLANG" -O2 -o "$OUT/c2/$n" "$f" 2>"$OUT/raw/$n.c2-build.log" \
        || echo "C build failed: $f (O2)" >&2
    t1=$(date +%s%N); echo "c2 $n $(( (t1 - t0) / 1000000 ))" >> "$OUT/compile_times.txt"
    t0=$(date +%s%N)
    "$CLANG" -O3 -o "$OUT/c3/$n" "$f" 2>"$OUT/raw/$n.c3-build.log" \
        || echo "C build failed: $f (O3)" >&2
    t1=$(date +%s%N); echo "c3 $n $(( (t1 - t0) / 1000000 ))" >> "$OUT/compile_times.txt"
    # -march=native -ffp-contract=fast mirror the flags A itself compiles with
    t0=$(date +%s%N)
    "$CLANG" -O3 -march=native -ffp-contract=fast -o "$OUT/cn/$n" "$f" \
        2>"$OUT/raw/$n.cn-build.log" || echo "C build failed: $f (native)" >&2
    t1=$(date +%s%N); echo "cn $n $(( (t1 - t0) / 1000000 ))" >> "$OUT/compile_times.txt"
done

for dir in a c2 c3 cn; do
    : > "$OUT/raw/$dir.txt"
    for bin in "$OUT/$dir"/*; do
        [ -x "$bin" ] || continue
        n=$(basename "$bin")
        [ -n "$FILTER" ] && case "$n" in *"$FILTER"*) ;; *) continue ;; esac
        for r in $(seq "$RUNS"); do
            "$bin" 2>>"$OUT/raw/$n.$dir.err" | sed "s/^/$n /" >> "$OUT/raw/$dir.txt"
        done
    done
done

echo
echo "A: ${A:-default}, C: $CLANG, runs: $RUNS"
echo
python3 tests/bench/summarize.py "$OUT/raw" | tee "$OUT/summary.md"
