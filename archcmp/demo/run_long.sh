#!/bin/sh
# demo/run_long.sh -- replay the 128 Gi-sample scenarios, intact and damaged.
#
#   round 1: both reels intact
#   round 2: the left reel's segment 17 fails its sound check
#
# Each round is one process: it builds both reels into the work directory,
# then re-opens them and runs the whole-reel query and the selection query.
# Each round reports its own wall time (limit 4 s) and peak RSS.  The command
# as a whole must finish within 80 s.
#
# Usage: demo/run_long.sh [workdir]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
WORK=${1:-"$ROOT/demo/long_out"}
DEADLINE=80
ROUND_LIMIT=4

mkdir -p "$WORK"
cd "$ROOT"

echo "== building tools =="
make -s all

fail=0
t_start=$(date +%s)
run_round() {
    label=$1; shift
    echo "== $label =="
    out=$(./build/reellong round "$WORK/long_L.acr" "$WORK/long_R.acr" --gen "$WORK" "$@" 2>&1) || true
    echo "$out" | grep -v '^ROUND' || true
    line=$(echo "$out" | grep '^ROUND' || true)
    echo "$line"
    if [ -z "$line" ]; then
        echo "!! $label produced no result line" >&2
        fail=1
        return
    fi
    secs=$(echo "$line" | sed -n 's/.*seconds=\([0-9.]*\).*/\1/p')
    wok=$(echo "$line" | sed -n 's/.*whole_ok=\([0-9]*\).*/\1/p')
    sok=$(echo "$line" | sed -n 's/.*sel_ok=\([0-9]*\).*/\1/p')
    iok=$(echo "$line" | sed -n 's/.*intersection_ok=\([0-9]*\).*/\1/p')
    if [ "$wok" != "1" ] || [ "$sok" != "1" ] || [ "$iok" != "1" ]; then
        echo "!! $label correctness check failed" >&2
        fail=1
    fi
    over=$(awk -v s="$secs" -v lim="$ROUND_LIMIT" 'BEGIN{print (s+0 > lim) ? 1 : 0}')
    if [ "$over" = "1" ]; then
        echo "!! $label took ${secs}s (limit ${ROUND_LIMIT}s)" >&2
        fail=1
    fi
}

run_round "round 1: intact" --verbose
run_round "round 2: left segment 17 sound CRC damaged" --damaged --verbose

t_end=$(date +%s)
elapsed=$(( t_end - t_start ))
echo
echo "== summary =="
echo "command total: ${elapsed}s (limit ${DEADLINE}s)"
if [ "$elapsed" -gt "$DEADLINE" ]; then
    echo "!! exceeded ${DEADLINE}s" >&2
    fail=1
fi

echo "reel files:"
ls -l "$WORK/long_L.acr" "$WORK/long_R.acr"
for f in "$WORK/long_L.acr" "$WORK/long_R.acr"; do
    size=$(stat -c %s "$f")
    if [ "$size" -gt 1048576 ]; then
        echo "!! $(basename "$f") is ${size} bytes, over 1 MiB" >&2
        fail=1
    fi
done

if [ "$fail" -ne 0 ]; then
    echo "LONG REPLAY FAILED" >&2
    exit 1
fi
echo "OK: both rounds under ${ROUND_LIMIT}s, reels under 1 MiB, command under ${DEADLINE}s"
