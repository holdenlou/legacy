#!/bin/bash
# PUSHB/POPB and the odd-SP interrupt path.
#
# The receiver pushes ONE byte (SP becomes odd), busy-waits, and is interrupted
# by a message while SP is odd. The handler runs on that odd frame, IRET restores
# the saved SP, and POPB must return the byte and put SP back where it was.
# "ODDOK" proves: 1-byte push, odd-address interrupt frame, IRET restore, POPB.
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-offscreen}"
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/pushbtest
rm -rf "$T" && mkdir -p "$T"
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
FAILS=0
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }
kill_davm() {
    if command -v pkill >/dev/null 2>&1; then pkill -f 'build/davm$EXE' 2>/dev/null || true
    else powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true; fi
}
build() {
    "$DASM" "$1" -o "$2.obj" 2>/dev/null
    "$DLINK" "$2.obj" -o "$2.bin" 2>/dev/null
}

cat > "$T/recv.asm" <<'EOF'
    LDSP B
    ST B, sp_even
    LDI A, 0x015A
    PUSHB A              ; one byte on the stack: SP is odd from here on
    LDSP B
    ST B, sp_odd
.wait:
    LD A, got
    LDI B, 1
    CMP A, B
    JNZ .wait
    POPB A               ; must return the low byte (0x5A), zero-extended
    LDI B, 0x5A
    CMP A, B
    JNZ .bad
    LDSP B
    LD C, sp_even
    CMP B, C
    JNZ .bad
    LDI A, pb_ok
    SEND
    HALT
.bad:
    LDI A, pb_no
    SEND
    HALT

handler:
    LDI A, 1
    ST A, got
    RET

    SECTION INTERRUPT
INTHANDLER0:
    CALL handler
    IRET
    ENDSECTION

    .data
; One VM word is 64 bits: a saved SP and a flag are .word, and a SEND block
; names target/msg_id/len as three words.
sp_even: .word 0
sp_odd:  .word 0
got:     .word 0
; PRINT "ODDOK" / "ODDNO" (target 1, msg id 2, len 5)
pb_ok:
    .word 1
    .word 2
    .word 5
    .byte 0x4f 0x44 0x44 0x4f 0x4b
pb_no:
    .word 1
    .word 2
    .word 5
    .byte 0x4f 0x44 0x44 0x4e 0x4f
EOF

cat > "$T/send.asm" <<'EOF'
    LDI A, pb
    SEND
    HALT
    .data
pb:
    .word 256           ; target 256 (the receiver)
    .word 9             ; msg id 9
    .word 0             ; len 0
EOF

build "$T/recv.asm" "$T/recv"
build "$T/send.asm" "$T/send"

kill_davm; sleep 1
./build/davm$EXE --debug-port 8799 "$T/recv.bin" "$T/send.bin" > "$T/out.log" 2>"$T/err.log" &
P=$!
for i in $(seq 1 40); do
    grep -q "ODD" "$T/out.log" 2>/dev/null && break
    sleep 0.2
done
sleep 0.5
kill "$P" 2>/dev/null || true
sleep 0.5

if grep -q "ODDOK" "$T/out.log"; then
    ok "PUSHB/POPB: odd-SP interrupt, IRET restore and the byte round trip"
elif grep -q "ODDNO" "$T/out.log"; then
    bad "PUSHB/POPB round trip failed (pop value or SP mismatch)"
else
    bad "no output (see $T/out.log / $T/err.log)"
fi
grep -a "stack" "$T/err.log" && bad "the VM reported a stack error"

echo "=== PUSHB/POPB TESTS DONE ($FAILS failures) ==="
[ "$FAILS" -eq 0 ] || exit 1
