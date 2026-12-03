#!/usr/bin/env bash
# Benchmark runner: A vs Python vs Rust vs C++ vs Ruby.
# Times each program (min of 3 runs) and emits a markdown table.
set -u
cd "$(dirname "$0")"

BENCHES="fib sumloop sieve floatloop"
# command templates: %b = bench name
run_cmd() {
    local lang="$1" b="$2"
    case "$lang" in
        a)   printf './%s_a' "$b" ;;
        cpp) printf './%s_cpp' "$b" ;;
        rs)  printf './%s_rs' "$b" ;;
        py)  printf 'python3 %s.py' "$b" ;;
        rb)  printf 'ruby %s.rb' "$b" ;;
    esac
}

time_one() {
    local lang="$1" b="$2"
    local cmd; cmd=$(run_cmd "$lang" "$b")
    local t0 t1
    t0=$(date +%s%N)
    eval "$cmd" >/dev/null 2>&1
    t1=$(date +%s%N)
    echo $(( (t1 - t0) / 1000000 ))   # ms
}

echo "| benchmark | A (compiled) | C++ -O2 | Rust -O | Python 3.14 | Ruby 3.2 |"
echo "|---|---|---|---|---|---|"
for b in $BENCHES; do
    row="$b"
    for lang in a cpp rs py rb; do
        best=999999999
        for r in 1 2 3; do
            ms=$(time_one "$lang" "$b")
            [ "$ms" -lt "$best" ] && best=$ms
        done
        if [ "$best" -ge 1000 ]; then
            printf -v cell "%.2f s" "$(echo "$best/1000" | bc -l)"
        else
            cell="${best} ms"
        fi
        row="$row | $cell"
    done
    echo "| $row |"
done
