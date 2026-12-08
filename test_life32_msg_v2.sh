#!/bin/bash
# The 32x32-tile Game of Life demo with a MESSAGE barrier (no atom anywhere).
#
# Same canvas, same mem map, same reference check as test_life32.sh. The only
# difference is the barrier: every tile reports to the control with a SEND and
# parks on IDLE; the control answers with REL / ACK messages. Nothing is shared
# between the VMs except the tiles' own mem map, so no ATOMADD is used at all.
#
# 1024 tile VMs (32x32 each) cover a 1024x1024 canvas and read each other's
# current frame through the FAR section. Every tile seeds itself from a seed the
# control drew from the host RNG, so the starting position is random per tile and
# per run; each tile's seed reaches the console through the control's "SEEDS"
# lines and the reference replays those seeds through the same LCG. The run ends
# with one PPM from DAVM_DISPLAY_DUMP, and that Python Life has to agree with it
# pixel for pixel - random start, exact result.
#
# This is the slow test: 1024 VMs on a small machine is minutes, not seconds.
#   GENS=4 ./test_life32_msg.sh    (default; the shipped setting is 4)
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
GRID=${GRID:-32}          # tiles per side (GPU_BATCH_MAX is 4096, so 1024 tiles run too)
T=build/test-tmp/life32_msg_v2_test
FAILS=0
TILES=$((GRID * GRID))

ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS + 1)); }

make -s
rm -rf "$T" && mkdir -p "$T"

# The run length is a DEFINE at the top of the control, which is what makes it
# adjustable in one place; the harness rewrites that line.
sed -e "s/^DEFINE GENLIMIT .*$/DEFINE GENLIMIT $GENS/"     -e "s/^DEFINE GRIDN .*$/DEFINE GRIDN $GRID/"     "$EX/life32_msg_v2_ctl.dasic" > "$T/ctl.dasic"
grep -q "^DEFINE GENLIMIT $GENS$" "$T/ctl.dasic" || { echo "cannot set GENLIMIT"; exit 1; }
grep -q "^DEFINE GRIDN $GRID$" "$T/ctl.dasic" || { echo "cannot set GRIDN"; exit 1; }
# The control INCLUDEs ../runtime/message.dasic, a path relative to the example it
# lives in. The copy in $T sits one directory lower, so point the include at the
# real file (in the native D:/ spelling dasic needs).
MSGINC=$(cygpath -m "$EX/../runtime/message.dasic" 2>/dev/null || echo "$EX/../runtime/message.dasic")
sed -i -e "s|^INCLUDE \"\.\./runtime/message\.dasic\"|INCLUDE \"$MSGINC\"|" "$T/ctl.dasic"
grep -q "^INCLUDE " "$T/ctl.dasic" || { echo "cannot re-point the INCLUDE"; exit 1; }

./mk_runtime.sh "$T/rt.obj" > /dev/null
"$DASIC" "$EX/life32_msg_v2_tile.dasic" "$T/tile.asm" > /dev/null
"$DASM"  "$T/tile.asm" -o "$T/tile.obj" > /dev/null
"$DLINK" "$T/tile.obj" "$T/rt.obj" -o "$T/life32_msg_v2_tile.bin" > /dev/null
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
grep -q "ready=$TILES" "$T/run.log" && ok "all $TILES tiles answered their config" \
    || bad "not every tile answered its config"
grep -q "maps=$TILES" "$T/run.log" && ok "all $TILES tiles reported their maps" \
    || bad "not every tile reported its maps"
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
    echo "test_life32_msg_v2: PASS"
else
    echo "test_life32_msg_v2: $FAILS failure(s)"
    exit 1
fi
