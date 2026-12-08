#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# Unified message test: VM ID plan / VM-to-VM message / interrupt frame / host
# services / IRET restoring SP.
#
# One VM word is 8 bytes, so every SEND block below is
#   target (8) | msg_id (8) | len in BYTES (8) | raw payload at +24
# and the interrupt frame is
#   +0 saved A | +8 pc | +16 saved SP | +24 sender | +32 msg_id | +40 len
#   | +48 payload bytes   (all header fields one 64-bit word)
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
# Headless test: Qt has nothing to draw on here, and its offscreen platform is
# how a Qt application runs without a display (PIXEL still reaches the log).
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-offscreen}"
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/msgtest
rm -rf "$T" && mkdir -p "$T"
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
FAILS=0

build() {
    "$DASM" "$1" -o "$2.obj" 2>/dev/null
    "$RT_MK" "$T/rt.obj" 2>/dev/null
    "$DLINK" "$2.obj" "$T/rt.obj" -o "$2.bin" 2>/dev/null
}
kill_davm() {
    if command -v pkill >/dev/null 2>&1; then pkill -f 'build/davm$EXE' 2>/dev/null || true
    else taskkill //F //IM davm.exe >/dev/null 2>&1 || true; fi
}
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }

# ---------- peer: every VM sends payload "ABC" msg_id=7 to 257; handler 0
# reports len (as a digit) + the payload bytes to the host, which proves both
# delivery and the frame layout ----------
cat > "$T/peer.asm" <<'EOF'
    ; SEND to VM 257: msg 7, payload A B C - SEND reads the block A points to
    LDI A, pb
    SEND
    IDLE
    IDLE
    HALT

    SECTION INTERRUPT
INTHANDLER0:
    CALL save_frame
    IRET
    ENDSECTION

; Inside a CALLed helper D = LDSP = frame_base - 8, so the length word is at
; D+48 and the payload bytes start at D+56. Every byte is read with LDBX (the
; frame carries raw bytes), so no helper is needed.
save_frame:
    LDSP D
    MOV A, D
    LDI B, 48
    ADD A, B
    LDX A, A          ; A = payload length in bytes
    LDI B, 48
    ADD A, B
    STB A, out_b0
    MOV A, D
    LDI B, 56
    ADD A, B
    LDBX A, A
    STB A, out_b1
    MOV A, D
    LDI B, 57
    ADD A, B
    LDBX A, A
    STB A, out_b2
    MOV A, D
    LDI B, 58
    ADD A, B
    LDBX A, A
    STB A, out_b3
    LDI A, out_blk
    SEND
    RET

    .data
; message block: target 257, msg id 7, len 3 BYTES, payload "ABC"
pb:
    .byte 0x01 0x01 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x07 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x03 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x41 0x42 0x43
; PRINT report: target 1, msg id 2, len 4, payload filled by the handler
out_blk:
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x02 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x04 0x00 0x00 0x00 0x00 0x00 0x00 0x00
out_b0: .byte 0
out_b1: .byte 0
out_b2: .byte 0
out_b3: .byte 0
EOF
build "$T/peer.asm" "$T/peer"

# ---------- hostsvc: PIXEL(1, x=5 y=7 color=0x1234) and PRINT(2, "Hi") ----------
cat > "$T/hostsvc.asm" <<'EOF'
    ; PIXEL(1): x=5 y=7 color=0x1234
    LDI A, pb
    SEND
    ; PRINT(2): "Hi"
    LDI A, sb
    SEND
    HALT

    .data
; PIXEL block: target 1, msg id 1, len 6 (x=5 y=7 color=0x1234, u16 LE each)
pb:
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x06 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x05 0x00
    .byte 0x07 0x00
    .byte 0x34 0x12
; PRINT block: target 1, msg id 2, len 2, "Hi"
sb:
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x02 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x02 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x48 0x69
EOF
build "$T/hostsvc.asm" "$T/hostsvc"

# ---------- nohandler: no interrupt section, a message must be ignored ----------
cat > "$T/nohandler.asm" <<'EOF'
    IDLE
    IDLE
    HALT
EOF
build "$T/nohandler.asm" "$T/nohandler"

# ---------- stack balance: the sender records SP before SEND; the receiver
# records SP after the interrupt returned. Equal means IRET restored SP and the
# whole frame was reclaimed ----------
cat > "$T/sb_send.asm" <<'EOF'
    LDSP C
    ST C, sp0
    ; SEND to VM 257: msg 7, len 0
    LDI A, pb
    SEND
    HALT

    .data
sp0:   .byte 0 0 0 0 0 0 0 0
; message block: target 257, msg id 7, len 0
pb:
    .byte 0x01 0x01 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x07 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x00 0x00 0x00 0x00 0x00 0x00 0x00 0x00
EOF
build "$T/sb_send.asm" "$T/sb_send"

cat > "$T/sb_recv.asm" <<'EOF'
    LDSP C
    ST C, sp0
.wait:
    LD A, got
    LDI B, 1
    CMP A, B
    JNZ .wait
    LDSP C
    ST C, sp1
    LD A, sp0
    LD B, sp1
    CMP A, B
    JZ .bal
    LDI A, pb_n
    SEND
    JMP .end
.bal:
    LDI A, pb_y
    SEND
.end:
    HALT

sb_recv_handler:
    LDI A, 1
    ST A, got
    RET

    SECTION INTERRUPT
INTHANDLER0:
    CALL sb_recv_handler
    IRET
    ENDSECTION

    .data
sp0:   .byte 0 0 0 0 0 0 0 0
sp1:   .byte 0 0 0 0 0 0 0 0
got:   .byte 0 0 0 0 0 0 0 0
; PRINT "SPOKY" / "SPOKN" (target 1, msg id 2, len 5)
pb_y:
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x02 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x05 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x53 0x50 0x4f 0x4b 0x59
pb_n:
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x02 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x05 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x53 0x50 0x4f 0x4b 0x4e
EOF
build "$T/sb_recv.asm" "$T/sb_recv"

kill_davm; sleep 1

waitfor() {  # waitfor <log> <pattern> [ticks of 0.2s]
    local i=0
    while [ $i -lt ${3:-40} ]; do
        grep -q "$2" "$1" 2>/dev/null && return 0
        sleep 0.2; i=$((i+1))
    done
    return 1
}

# ===== scenario 1: VM-to-VM message + interrupt frame =====
./build/davm$EXE --debug-port 8793 "$T/peer.bin@2" > "$T/peer.log" 2>"$T/peer.err" &
P1=$!
waitfor "$T/peer.log" "3ABC" 40
sleep 1
kill "$P1" 2>/dev/null || true
sleep 1
grep -q "3ABC"  "$T/peer.log" && ok "VM-to-VM message + handler frame (len=3 -> '3', data=ABC)" || bad "handler frame"
grep -q "user VM ids from 256, 2 live" "$T/peer.err" && ok "user VM ids start at 256 (2 VMs)" || bad "VM id plan"

# ===== scenario 2: host services PIXEL / PRINT (plus a VM without a handler) =====
kill_davm; sleep 1
./build/davm$EXE --debug-port 8795 "$T/hostsvc.bin@1" "$T/nohandler.bin@1" > "$T/host.log" 2> "$T/host.err" &
P2=$!
waitfor "$T/host.log" "Hi" 40
sleep 1
kill "$P2" 2>/dev/null || true
sleep 1
# PIXEL has no line of its own any more (the display window is its output), so the
# test proves the message reached the host service instead of the unknown-message
# branch - a PIXEL that nobody dispatched prints "unknown msg_id 1".
grep -q "unknown msg_id" "$T/host.err" && bad "PIXEL message -> host display service (took unknown msg_id)" || ok "PIXEL message -> host display service"
grep -q "Hi" "$T/host.log" && ok "PRINT message -> host output" || bad "PRINT message"
grep -q "user VM ids from 256, 2 live" "$T/host.err" && ok "a VM without a handler does not crash and keeps its id" || bad "VM without a handler"

# ===== scenario 3: IRET restores the pre-interrupt SP =====
kill_davm; sleep 1
./build/davm$EXE --debug-port 8796 "$T/sb_send.bin" "$T/sb_recv.bin" > "$T/sb.log" 2> "$T/sb.err" &
P3=$!
waitfor "$T/sb.log" "SPOK" 40
sleep 1
kill "$P3" 2>/dev/null || true
sleep 1
if grep -q "SPOKY" "$T/sb.log"; then ok "IRET restores the old SP (frame fully reclaimed)"
elif grep -q "SPOKN" "$T/sb.log"; then bad "IRET did not restore the old SP (SP drift)"
else bad "IRET SP test produced no output"; fi

echo "=== MESSAGE TESTS DONE ($FAILS failures) ==="
[ "$FAILS" -eq 0 ] || exit 1
