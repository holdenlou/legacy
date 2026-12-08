#!/bin/bash
# The node must install the whole ABI, not just the UI half.
#
# A regression gate for a real failure: davm_ui_fill_imports() copied the
# graphics block at [27] only when the whole block fit in DAVM_IMP_COUNT, so a
# ui_service.o compiled before an ABI append dropped the block with no message.
# A node that drew UI-RECT perfectly then trapped on its first GFX call:
#   [VM] FCALLR 34 (?): not implemented on this node      (GFX-RES-IMAGE)
# No existing node test caught it because they all drive UI imports only, and
# the desktop host installs the table by a different path (gfx_bind_install).
#
# The probe touches a slot near each end of the block on purpose: the first
# (GFX-BEGIN, ABI 28) and the newest (GFX-TEXTURE-RECT, ABI 42), plus the atlas
# upload a sprite demo hits first.
set -e
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"

cd "$(dirname "$0")"
EXE=$([ -f build/davm.exe ] && echo .exe)
T=build/test-tmp/gfximports
PY=${PY:-python}
TW=$(cygpath -m "$T" 2>/dev/null || echo "$T")
rm -rf "$T" && mkdir -p "$T"
DASIC=../../dasic/build/dasic
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
DAVM=./build/davm
FAILS=0
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }

cat > "$T/probe.dasic" <<'DASIC'
MODE EXPERT
; One call to each end of the graphics block, so a node that is missing any of
; it traps here instead of in the middle of an application. The names are
; declared here rather than included from gfx/gfx.dasic: this test is about the
; name -> slot mapping in davm_imports.h reaching the node's table.
FOREIGN GFX-BEGIN(W AS INT, H AS INT) RETURNS INT
;summary: start a frame
;PARAM W: width in logical pixels
;PARAM H: height in logical pixels
;RETURN: 0
FOREIGN GFX-END() RETURNS INT
;summary: close the frame
;RETURN: 0
FOREIGN GFX-RES-IMAGE(AT AS INT, N AS INT, W AS INT, H AS INT) RETURNS INT
;summary: create an image resource
;PARAM AT: guest address of the pixels
;PARAM N: byte count
;PARAM W: image width
;PARAM H: image height
;RETURN: the texture handle
FOREIGN GFX-TEXTURE-RECT(HND AS INT, DX AS INT, DY AS INT, DW AS INT, DH AS INT, FLAGS AS INT, SX AS INT, SY AS INT, SW AS INT, SH AS INT) RETURNS INT
;summary: draw one source rectangle of a texture
;PARAM HND: texture handle
;PARAM DX: destination left
;PARAM DY: destination top
;PARAM DW: destination width
;PARAM DH: destination height
;PARAM FLAGS: flip flags
;PARAM SX: source left
;PARAM SY: source top
;PARAM SW: source width
;PARAM SH: source height
;RETURN: 0

DIM P[16] AS BYTE ; a 2x2 ARGB image (the smallest legal upload)
DIM H AS INT      ; the texture handle
DIM R AS INT      ; call result
DIM I AS INT      ; fill cursor

LET I = 0
WHILE I < 16
    LET P[I] = 255
    LET I = I + 1
END WHILE
LET R = GFX-BEGIN(64, 64)
LET H = GFX-RES-IMAGE(REF P[0], 16, 2, 2)
LET R = GFX-TEXTURE-RECT(H, 0, 0, 32, 32, 0, 0, 0, 2, 2)
LET R = GFX-END()
PRINT "GFX IMPORTS OK handle=", H, "\n"
DASIC

"$DASIC" "$T/probe.dasic" "$T/probe.asm" > "$T/dasic.log" 2>&1 || {
    bad "the probe does not compile (see $T/dasic.log)"; exit 1; }
"$DASM" "$TW/probe.asm" -o "$TW/probe.obj" > "$T/dasm.log" 2>&1 || {
    bad "the probe does not assemble (see $T/dasm.log)"; exit 1; }
"$RT_MK" "$T/rt.obj" > "$T/rt.log" 2>&1 || {
    bad "the runtime does not build (see $T/rt.log)"; exit 1; }
"$DLINK" "$TW/probe.obj" "$TW/rt.obj" -o "$TW/probe.bin" > "$T/dlink.log" 2>&1 || {
    bad "the probe does not link (see $T/dlink.log)"; exit 1; }

# The node opens a window for GFX-BEGIN; offscreen keeps the test display-free.
QT_QPA_PLATFORM=offscreen "$DAVM" "$TW/probe.bin" > "$T/out.log" 2>&1
RC=$?
LOG="$T/out.log"

if [ "$RC" -eq 0 ]; then
    ok "the node ran a GFX guest to a clean exit"
else
    bad "the node exited $RC on a GFX guest"
fi
if grep -q "GFX IMPORTS OK" "$LOG"; then
    ok "GFX-RES-IMAGE and GFX-TEXTURE-RECT returned"
else
    bad "the guest never reached its last print"
fi
if grep -q "not implemented on this node" "$LOG"; then
    bad "an ABI slot is empty: $(grep -m1 'not implemented on this node' "$LOG")"
else
    ok "every graphics slot the probe calls is installed"
fi
if grep -q "FCALLR" "$LOG"; then
    bad "the VM refused a host call: $(grep -m1 FCALLR "$LOG")"
else
    ok "no host call was refused"
fi

if [ "$FAILS" -eq 0 ]; then
    echo "== all checks passed =="
else
    echo "== $FAILS check(s) failed =="
    echo "--- node log ---"
    cat "$LOG"
fi
exit $((FAILS > 0))
