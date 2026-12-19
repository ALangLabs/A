#!/bin/sh
# Slice cost of the LLM access pattern: a 134 MB fp32 weight tensor
# (8192 x 4096), sliced per head. Views make a contiguous slice O(1); the
# retained pair shows peak RSS for eight live heads with and without a
# detach, which is the copy the pre-view code paid for every slice.
set -u
A=${1:-build/a}
here=$(dirname "$0")
for f in bench_slices bench_retained_views bench_retained_copies; do
    echo "== $f"
    /usr/bin/time -f 'wall=%es rss=%MkB' "$A" run "$here/$f.astra" 2>&1 | grep -Ev '^\s*(\||=|-->|\^)' 
done
