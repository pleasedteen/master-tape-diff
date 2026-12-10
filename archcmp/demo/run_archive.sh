#!/bin/sh
# demo/run_archive.sh -- split-file archive (分件归档) acceptance command.
#
# Builds the canonical delivery: 32 Mi arbitrary 16-bit samples delivered as
# 8 sound files of 4 Mi samples each, plus one XOR parity recovery shard and
# the CRC-protected manifest (the whole set is ~72.0 MiB, under the 74 MiB
# cap).  Then runs three independent audit processes (one per damage case):
#
#   round A: piece 3 truncated by 1 MiB            -> archive self-recovers,
#             readback is bit-identical to the old ACR1 reel (0 diff ranges)
#   round B: piece 5 checksum failure (overwrite)  -> same recovery
#   round C: pieces 2 and 6 damaged simultaneously  -> only intact pieces are
#             trusted; whole-reel and selection comparison against the old
#             reel mark exactly the two affected spans, and the selection is
#             exactly whole ∩ selection
#
# Every audit process prints one AUDIT line with its peak RSS (getrusage
# VmHWM); the script enforces the 48 MiB budget per process and a wall-clock
# deadline.  Usage: demo/run_archive.sh [workdir]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
WORK=${1:-"$ROOT/demo/archive-out"}
case "$WORK" in
    /*) ;;
    *) WORK=$(pwd)/"$WORK" ;;   # resolve relative workdir before `cd "$ROOT"`
esac
BUDGET_KB=49152          # 48 MiB
SIZE_LIMIT=77594624      # 74 MiB = 74 * 1024 * 1024 bytes
DEADLINE=240
MI=$((1024 * 1024))
SEL_B=$((10 * MI))
SEL_E=$((30 * MI))

START_TS=$(date +%s)
mkdir -p "$WORK"
cd "$ROOT"

echo "== building tools =="
make -s all

BASE="$WORK/base"
ARC="$BASE/arc"
OLD="$BASE/old.acr"
rm -rf "$BASE" "$WORK/case_trunc" "$WORK/case_crc" "$WORK/case_two"
mkdir -p "$BASE"

echo
echo "== building canonical split archive in $ARC =="
./build/archgen gen "$ARC" \
    --total $((32 * MI)) --piece $((4 * MI)) --seed 20261210 \
    --old "$OLD" 2>&1 | sed -n '1,12p'

total_bytes=$(find "$ARC" -type f -printf '%s\n' | awk '{s+=$1} END {print s}')
size_mib=$(awk "BEGIN { printf \"%.3f\", $total_bytes / 1048576 }")
echo "archive set: $total_bytes bytes = ${size_mib} MiB (cap $SIZE_LIMIT bytes / 74 MiB)"
if [ "$total_bytes" -gt "$SIZE_LIMIT" ]; then
    echo "!! archive set $total_bytes bytes exceeds 74 MiB" >&2
    exit 1
fi
for k in 0000 0001 0002 0003 0004 0005 0006 0007; do
    sz=$(stat -c %s "$ARC/piece_$k.pcm")
    # 4 Mi samples * 2 bytes per i16 sample = 8 MiB per sound file.
    if [ "$sz" -ne $((8 * MI)) ]; then
        echo "!! piece_$k.pcm is $sz bytes, expected $((8 * MI))" >&2
        exit 1
    fi
done
parsz=$(stat -c %s "$ARC/parity.pcm")
[ "$parsz" -eq $((8 * MI)) ] || { echo "!! parity.pcm size $parsz" >&2; exit 1; }
echo "size/layout OK: 8 x 8 MiB pieces + 8 MiB parity + manifest"
echo

fail=0

# run_audit <label> <arc> <expect-recovered|-> <expect-bad|->
# Validates ok/intersection/RSS and leaves the AUDIT line in $AUDIT_LINE.
run_audit() {
    label=$1; arc=$2; rec=$3; bad=$4
    echo "== $label =="
    set +e
    if [ "$rec" != "-" ] && [ "$bad" != "-" ]; then
        out=$(./build/archaudit verify "$arc" --old "$OLD" \
            --sel-begin "$SEL_B" --sel-end "$SEL_E" \
            --expect-recovered "$rec" --expect-bad "$bad" --verbose 2>&1)
    elif [ "$rec" != "-" ]; then
        out=$(./build/archaudit verify "$arc" --old "$OLD" \
            --sel-begin "$SEL_B" --sel-end "$SEL_E" \
            --expect-recovered "$rec" --verbose 2>&1)
    else
        out=$(./build/archaudit verify "$arc" --old "$OLD" \
            --sel-begin "$SEL_B" --sel-end "$SEL_E" \
            --expect-bad "$bad" --verbose 2>&1)
    fi
    rc=$?
    set -e
    echo "$out" | grep -v '^AUDIT' | sed -n '1,40p' || true
    AUDIT_LINE=$(echo "$out" | grep '^AUDIT' || true)
    echo "$AUDIT_LINE"
    if [ "$rc" -ne 0 ]; then
        echo "!! $label archaudit exited $rc" >&2
        fail=1
    fi
    if [ -z "$AUDIT_LINE" ]; then
        echo "!! $label produced no AUDIT line" >&2
        fail=1
        return 0
    fi
    ok=$(echo "$AUDIT_LINE" | sed -n 's/.* ok=\([0-9]*\).*/\1/p')
    rss=$(echo "$AUDIT_LINE" | sed -n 's/.* rss_kb=\([0-9]*\).*/\1/p')
    iok=$(echo "$AUDIT_LINE" | sed -n 's/.* intersection_ok=\([0-9]*\).*/\1/p')
    if [ "$ok" != "1" ] || [ "$iok" != "1" ]; then
        echo "!! $label correctness flags ok=$ok intersection_ok=$iok" >&2
        fail=1
    fi
    if [ -z "$rss" ] || [ "$rss" -gt "$BUDGET_KB" ]; then
        echo "!! $label peak RSS ${rss:-?} kB exceeds $BUDGET_KB kB (48 MiB)" >&2
        fail=1
    else
        echo "peak RSS: ${rss} kB (budget $BUDGET_KB kB)"
    fi
    echo
}

assert_spec() {
    label=$1; needle=$2
    if echo "$AUDIT_LINE" | grep -Fq "$needle"; then
        echo "range check OK: $needle"
    else
        echo "!! $label: expected AUDIT substring not found:" >&2
        echo "   $needle" >&2
        fail=1
    fi
}

# ---- round A: one truncated sound file -> full recovery -------------------
mkdir -p "$WORK/case_trunc"
cp -a "$ARC" "$WORK/case_trunc/arc"
./build/archgen damage "$WORK/case_trunc/arc" --piece 3 \
    --mode truncate --cut $((1 * MI))
run_audit "round A: piece 3 truncated (1 MiB tail cut), parity recovery" \
    "$WORK/case_trunc/arc" 3 -
echo "$AUDIT_LINE" | grep -Fq 'recovered=1' || { echo "!! A: recovery not used" >&2; fail=1; }
echo "$AUDIT_LINE" | grep -Fq 'whole_ranges=0' || { echo "!! A: whole reel not identical to old" >&2; fail=1; }
echo "$AUDIT_LINE" | grep -Fq 'sel_ranges=0' || { echo "!! A: selection not identical to old" >&2; fail=1; }

# ---- round B: one checksum failure -> full recovery ----------------------
mkdir -p "$WORK/case_crc"
cp -a "$ARC" "$WORK/case_crc/arc"
./build/archgen damage "$WORK/case_crc/arc" --piece 5 --mode corrupt
run_audit "round B: piece 5 checksum failure, parity recovery" \
    "$WORK/case_crc/arc" 5 -
echo "$AUDIT_LINE" | grep -Fq 'recovered=1' || { echo "!! B: recovery not used" >&2; fail=1; }
echo "$AUDIT_LINE" | grep -Fq 'whole_ranges=0' || { echo "!! B: whole reel not identical to old" >&2; fail=1; }
echo "$AUDIT_LINE" | grep -Fq 'sel_ranges=0' || { echo "!! B: selection not identical to old" >&2; fail=1; }

# ---- round C: two pieces damaged -> mark exactly the affected spans ------
mkdir -p "$WORK/case_two"
cp -a "$ARC" "$WORK/case_two/arc"
./build/archgen damage "$WORK/case_two/arc" --piece 2 \
    --mode truncate --cut $((1 * MI))
./build/archgen damage "$WORK/case_two/arc" --piece 6 --mode corrupt
run_audit "round C: pieces 2 and 6 damaged simultaneously, trust intact pieces" \
    "$WORK/case_two/arc" - 2,6
echo "$AUDIT_LINE" | grep -Fq 'bad=2' || { echo "!! C: expected 2 bad segments" >&2; fail=1; }
echo "$AUDIT_LINE" | grep -Fq 'recovered=0' || { echo "!! C: no recovery should be claimed" >&2; fail=1; }
# piece k spans [k*4Mi,(k+1)*4Mi): p2=[8Mi,12Mi), p6=[24Mi,28Mi).
assert_spec "C whole" \
    'whole_spec=only-left-unreadable[8388608,12582912),only-left-unreadable[25165824,29360128)'
# selection [10Mi,30Mi) clips p2 to [10Mi,12Mi) and keeps all of p6.
assert_spec "C selection" \
    'sel_spec=only-left-unreadable[10485760,12582912),only-left-unreadable[25165824,29360128)'

elapsed=$(( $(date +%s) - START_TS ))
echo "== summary =="
echo "archive set: ${size_mib} MiB (cap 74 MiB); three audit processes; elapsed ${elapsed}s (limit ${DEADLINE}s)"
if [ "$elapsed" -gt "$DEADLINE" ]; then
    echo "!! exceeded ${DEADLINE}s" >&2
    fail=1
fi
if [ "$fail" -ne 0 ]; then
    echo "ARCHIVE DEMO FAILED" >&2
    exit 1
fi
echo "OK: single-piece damage recovered from the archive alone; two-piece damage"
echo "    marked exactly; all audit peak RSS <= ${BUDGET_KB} kB; set <= 74 MiB"
