#!/bin/bash
# The 32x32-tile Game of Life demo, end to end, against a reference implementation.
#
# 1024 tile VMs (32x32 each) cover a 1024x1024 canvas - the panel's kMaxSide -
# and read each other's current frame through the FAR section; the control VM
# owns the frame clock. Every tile seeds itself from the host RNG, so the
# starting position is random per tile and per run; each tile's seed reaches the
# console through the control's "SEEDS" lines and the reference replays those
# seeds through the same LCG. The run ends with one PPM from DAVM_DISPLAY_DUMP,
# and that Python Life (single grid, dead borders) has to agree with it pixel for
# pixel - random start, exact result. That checks the mechanism, not just "it
# ran": the seam cells read the neighbour tiles, so a wrong direction slot, a
# stale frame or a broken barrier shows up as pixels.
#
# This is the slow test: 1024 VMs on a small machine is minutes, not seconds.
#   GENS=4 ./test_life32.sh        (default; the shipped setting is 4)
set -e
mkdir -p build/test-tmp

cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)
ROOT=$(pwd)

DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
DASIC=../../dasic/build/dasic
EX=../../ide/examples
GENS=${GENS:-4}
T=build/test-tmp/life32_test
FAILS=0

ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS + 1)); }

make -s
rm -rf "$T" && mkdir -p "$T"

# The run length is a DEFINE at the top of the control, which is what makes it
# adjustable in one place; the harness rewrites that line.
sed "s/^DEFINE GENLIMIT .*$/DEFINE GENLIMIT $GENS/" "$EX/life32_ctl.dasic" > "$T/ctl.dasic"
grep -q "^DEFINE GENLIMIT $GENS$" "$T/ctl.dasic" || { echo "cannot set GENLIMIT"; exit 1; }

./mk_runtime.sh "$T/rt.obj" > /dev/null
"$DASIC" "$EX/life32_tile.dasic" "$T/tile.asm" > /dev/null
"$DASM"  "$T/tile.asm" -o "$T/tile.obj" > /dev/null
"$DLINK" "$T/tile.obj" "$T/rt.obj" -o "$T/life32_tile.bin" > /dev/null
"$DASIC" "$T/ctl.dasic" "$T/ctl.asm" > /dev/null
"$DASM"  "$T/ctl.asm" -o "$T/ctl.obj" > /dev/null
"$DLINK" "$T/ctl.obj" "$T/rt.obj" -o "$T/ctl.bin" > /dev/null

# DAVM_DISPLAY_WINDOW=0 keeps the Qt window out of a headless run: the dump is
# all this test needs, and the offscreen plugin can crash on the last widget's
# teardown (exit 139 after all the work is done).
# stdout and stderr stay apart: the guests PRINT into stdout and the host
# writes its diagnostics to stderr, so a merged file lets an "[VM n] exit code"
# line land in the middle of a guest's "generation: N" - exactly what a grep
# for the final line then misses.
rc=0
( cd "$T" && QT_QPA_PLATFORM=offscreen DAVM_DISPLAY_WINDOW=0 \
    DAVM_DISPLAY_DUMP=frame.ppm timeout 900 "$ROOT/build/davm$EXE" ctl.bin \
    > run.log 2> run.err ) || rc=$?

[ "$rc" -eq 0 ] && ok "davm exited 0" || bad "davm exited $rc"
grep -q "ready=1024" "$T/run.log" && ok "all 1024 tiles registered their handler" \
    || bad "not every tile reported READY"
grep -q "maps=1024" "$T/run.log" && ok "all 1024 tiles queued their maps" \
    || bad "not every tile reported MAPDONE"
grep -q "generation: $GENS" "$T/run.log" && ok "$GENS generations reached" \
    || bad "the frame clock did not finish"
grep -q "\[far\]" "$T/run.err" && bad "FAR faults in the run" || ok "no FAR faults"
[ -s "$T/frame.ppm" ] && ok "frame dumped" || bad "no PPM written"

if [ -s "$T/frame.ppm" ]; then
    python3 ./life32_ref.py "$GENS" "$T/frame.ppm" "$T/run.log" && ok "frame matches the reference" \
        || bad "frame differs from the reference"
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "test_life32: PASS"
else
    echo "test_life32: $FAILS failure(s)"
    exit 1
fi
