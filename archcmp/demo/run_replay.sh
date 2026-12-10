#!/bin/sh
# demo/run_replay.sh -- the one local replay command.
#
# Builds a pair of 32 Mi-sample reels (one with a 56 MiB per-sample segment)
# plus a damaged copy, then runs two rounds, each in its own process:
#
#   round 1: both reels intact
#   round 2: left reel's per-sample segment has a damaged tail
#
# Each round opens both reels and performs the whole-reel query followed by
# the selection query.  It checks that the selection result equals the
# whole-reel result clipped to the selection, and reports the process's peak
# resident set (VmHWM).  The script enforces the 48 MiB budget per round and
# the 80 s wall-clock limit.
#
# Usage: demo/run_replay.sh [workdir]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
WORK=${1:-"$ROOT/demo/out"}
BUDGET_KB=49152          # 48 MiB
DEADLINE=80

mkdir -p "$WORK"
cd "$ROOT"

echo "== building tools =="
make -s all

echo
echo "== building reels in $WORK =="
t_build_start=$(date +%s)
./build/reelgen "$WORK" --damaged "$WORK/reel_L_damaged.acr"
t_build_end=$(date +%s)

./build/reelinfo "$WORK/reel_L.acr" | sed -n '1,20p'
echo

fail=0
run_round() {
    label=$1; left=$2; right=$3
    echo "== $label =="
    out=$(./build/replay round "$left" "$right" --verbose 2>&1) || true
    # Query result lines come from stderr (--verbose) and the ROUND line from
    # stdout; both are captured together above.
    echo "$out" | sed -n '1,200p' | grep -v '^ROUND' || true
    line=$(echo "$out" | grep '^ROUND' || true)
    echo "$line"
    if [ -z "$line" ]; then
        echo "!! $label produced no result line" >&2
        fail=1
        return
    fi
    rss=$(echo "$line" | sed -n 's/.*peak_rss_kb=\([0-9]*\).*/\1/p')
    iok=$(echo "$line" | sed -n 's/.*intersection_ok=\([0-9]*\).*/\1/p')
    wok=$(echo "$line" | sed -n 's/.*whole_ok=\([0-9]*\).*/\1/p')
    sok=$(echo "$line" | sed -n 's/.*sel_ok=\([0-9]*\).*/\1/p')
    if [ "$rss" -gt "$BUDGET_KB" ]; then
        echo "!! $label peak RSS ${rss} kB exceeds 48 MiB" >&2
        fail=1
    fi
    if [ "$iok" != "1" ] || [ "$wok" != "1" ] || [ "$sok" != "1" ]; then
        echo "!! $label correctness check failed" >&2
        fail=1
    fi
    echo
}

t_round_start=$(date +%s)
run_round "round 1: segment B intact" "$WORK/reel_L.acr" "$WORK/reel_R.acr"
run_round "round 2: segment B tail damaged" "$WORK/reel_L_damaged.acr" "$WORK/reel_R.acr"
t_round_end=$(date +%s)

build_s=$(( t_build_end - t_build_start ))
round_s=$(( t_round_end - t_round_start ))
elapsed=$(( t_round_end - t_build_start ))
echo "== summary =="
echo "reel build: ${build_s}s, two rounds: ${round_s}s, command total: ${elapsed}s (limit ${DEADLINE}s)"
if [ "$elapsed" -gt "$DEADLINE" ]; then
    echo "!! exceeded ${DEADLINE}s" >&2
    fail=1
fi
if [ "$fail" -ne 0 ]; then
    echo "DEMO FAILED" >&2
    exit 1
fi
echo "OK: both rounds under $BUDGET_KB kB peak RSS, selection equals whole ∩ selection"
