#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# PIXEL (1) / PIXEL_FLUSH (9) on the x86linux host: the shared window.
#
# Covers what the display service promises:
#   1. a program that never draws opens no window at all;
#   2. the first PIXEL opens one 128x64 panel (scaled) and drawing follows the
#      colour the message carried (RGB565), PIXEL_FLUSH puts it up;
#   3. two VMs draw into the SAME window - one window, both colours.
#
# Needs Xvfb, xwininfo, ImageMagick's import and python3. Without them the test
# skips instead of failing (a headless CI without X is not a broken platform).
set -e
mkdir -p build/test-tmp

cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

for t in xvfb-run xwininfo import python3; do
    command -v "$t" >/dev/null 2>&1 || { echo "SKIP: $t is not installed"; exit 0; }
done

# Re-enter ourselves inside a private X server.
if [ -z "$DISPLAY" ]; then
    SELF="$(cd "$(dirname "$0")" && pwd)/$(basename "$0")"
    exec xvfb-run -a --server-args="-screen 0 1024x768x24" "$SELF" "$@"
fi

T=build/test-tmp/displaytest
rm -rf "$T" && mkdir -p "$T"
DASIC=../../dasic/build/dasic
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
DAVM=./build/davm
FAILS=0
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }

build() {   # build <name>; the .dasic is in $T
    "$DASIC" "$T/$1.dasic" "$T/$1.asm" >/dev/null
    "$DASM" "$T/$1.asm" -o "$T/$1.obj" >/dev/null
    "$RT_MK" "$T/rt.obj" >/dev/null
    "$DLINK" "$T/$1.obj" "$T/rt.obj" -o "$T/$1.bin" >/dev/null
}

# ---- guest sources: a red band, a blue block, and one that never draws ----
cat > "$T/red.dasic" <<'EOF'
MODE STANDARD
; red band at y=10, x=0..20, then hold the process alive
EXTERN PLOT(X AS INT, Y AS INT, COLOR AS INT) RETURNS INT
; Draw one dot.
; PARAM X: column
; PARAM Y: row
; PARAM COLOR: rgb565 colour
; RETURN: 0
EXTERN SHOW() RETURNS INT
; Present the buffered dots.
; RETURN: 0
DIM I AS INT ; loop counter
DIM R AS INT ; call result
LET I = 0
LOOP:
IF I > 20 THEN GOTO DONE
    LET R = PLOT(I, 10, 0xF800)
    LET I++
    GOTO LOOP
DONE:
LET R = SHOW()
HOLD:
GOTO HOLD
END
EOF

cat > "$T/blue.dasic" <<'EOF'
MODE STANDARD
; blue 4x4 block at (100,50), then hold the process alive
EXTERN PLOT(X AS INT, Y AS INT, COLOR AS INT) RETURNS INT
; Draw one dot.
; PARAM X: column
; PARAM Y: row
; PARAM COLOR: rgb565 colour
; RETURN: 0
EXTERN SHOW() RETURNS INT
; Present the buffered dots.
; RETURN: 0
DIM X AS INT ; block column
DIM Y AS INT ; block row
DIM R AS INT ; call result
LET Y = 0
BY:
LET X = 0
BX:
    LET R = PLOT(100 + X, 50 + Y, 0x001F)
    LET X++
    IF X != 4 THEN GOTO BX
    LET Y++
    IF Y != 4 THEN GOTO BY
LET R = SHOW()
HOLD:
GOTO HOLD
END
EOF

cat > "$T/nodraw.dasic" <<'EOF'
MODE STANDARD
; never plots: no window may exist
PRINT "no draw\n"
HOLD:
GOTO HOLD
END
EOF

build red
build blue
build nodraw

# ---- run: two VMs, one window ----
"$DAVM" "$T/red.bin" "$T/blue.bin" > "$T/run.log" 2> "$T/run.err" &
PID=$!
sleep 3

WINDOWS=$(xwininfo -root -tree 2>/dev/null | grep -c 'DAVM display' || true)
if [ "$WINDOWS" = "1" ]; then
    ok "two VMs share one window"
else
    bad "two VMs share one window (found $WINDOWS)"
fi
GEOM=$(xwininfo -root -tree 2>/dev/null | grep 'DAVM display' | grep -oE '[0-9]+x[0-9]+\+[0-9-]+\+[0-9-]+' | head -1)
case "${GEOM%%+*}" in
    768x384) ok "the window is the 128x64 panel at 6x ($GEOM)";;
    *)       bad "the window is the 128x64 panel at 6x (got '$GEOM')";;
esac

import -window root "$T/shot.ppm" 2>/dev/null || true
kill $PID 2>/dev/null || true
wait $PID 2>/dev/null || true

if [ -s "$T/shot.ppm" ] && python3 - "$T/shot.ppm" <<'PY'
import sys
d = open(sys.argv[1], 'rb').read()
parts, i = [], 0
while len(parts) < 4:
    while d[i:i+1].isspace():
        i += 1
    j = i
    while not d[j:j+1].isspace():
        j += 1
    parts.append(d[i:j])
    i = j
w, h, maxv = int(parts[1]), int(parts[2]), int(parts[3])
bpc = 2 if maxv > 255 else 1
px = d[i+1:]
S = 6
def at(x, y):
    o = (y * w + x) * 3 * bpc
    if bpc == 1:
        return px[o], px[o+1], px[o+2]
    r = (px[o] << 8 | px[o+1]) * 255 // maxv
    g = (px[o+2] << 8 | px[o+3]) * 255 // maxv
    b = (px[o+4] << 8 | px[o+5]) * 255 // maxv
    return r, g, b
checks = [
    ("red band (5,10) walks the RGB565 colour", (5*S+3, 10*S+3), (255, 0, 0)),
    ("red band (20,10)",                        (20*S+3, 10*S+3), (255, 0, 0)),
    ("blue block (101,51)",                     (101*S+3, 51*S+3), (0, 0, 255)),
    ("blue block (103,53)",                     (103*S+3, 53*S+3), (0, 0, 255)),
    ("background stays black",                  (5*S+3, 40*S+3), (0, 0, 0)),
]
bad = 0
for name, (x, y), want in checks:
    got = at(x, y)
    close = all(abs(a - b) <= 8 for a, b in zip(got, want))
    print(("PASS: " if close else "FAIL: ") + name + (" = %s" % (got,)))
    bad += 0 if close else 1
sys.exit(1 if bad else 0)
PY
then
    ok "the dots are drawn in the colours the messages carried"
else
    bad "the dots are drawn in the colours the messages carried"
fi

# ---- run: a program that never draws opens no window ----
"$DAVM" "$T/nodraw.bin" > "$T/plain.log" 2> "$T/plain.err" &
PID=$!
sleep 2
NONE=$(xwininfo -root -tree 2>/dev/null | grep -c 'DAVM display' || true)
kill $PID 2>/dev/null || true
wait $PID 2>/dev/null || true
if [ "$NONE" = "0" ]; then
    ok "no window before the first PIXEL"
else
    bad "no window before the first PIXEL (found $NONE)"
fi

if [ "$FAILS" -eq 0 ]; then
    echo "=== all display tests passed ==="
else
    echo "=== $FAILS FAILURES ==="
    exit 1
fi
