#!/bin/bash
# FAR section, end to end: VM 256 maps 4 bytes of its own memory into VM 257's
# FAR slots [0,4) with the MEM host service (msg 11), 257 reads and writes them
# with FARLD/FARST, and 256 sees the write in its own memory afterwards.
#
#   256 (exporter, no FAR section)          257 (FAR section, 16 bytes)
#   src[0..1] = 0xBEEF  <---- map ---->     FARLD slot 0   must be 0xBEEF
#   w6 = src+2          <---- write --->    FARST slot 2 = 0x5AA5
#   prints 'Y' when its own w6 shows the write
#
# The mapping is only applied by the host, so the exporter sends 257 a "go"
# message AFTER the MAP answer arrives - that is the whole handshake, and it
# also keeps the test free of sleeps.
set -e
mkdir -p build/test-tmp

cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)
T=build/test-tmp/fartest
PY=${PY:-python}
TW=$(cygpath -m "$T" 2>/dev/null || echo "$T")
rm -rf "$T" && mkdir -p "$T"
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
FAILS=0

build() {
    "$DASM" "$1" -o "$2.obj" 2>/dev/null
    "$DLINK" "$2.obj" -o "$2.bin" 2>/dev/null
}
kill_davm() {
    if command -v pkill >/dev/null 2>&1; then pkill -f 'build/davm$EXE' 2>/dev/null || true
    else powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true; fi
}
ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }
waitfor() {  # waitfor <log> <pattern> [ticks of 0.2s]
    local i=0
    while [ $i -lt ${3:-50} ]; do
        grep -q "$2" "$1" 2>/dev/null && return 0
        sleep 0.2; i=$((i+1))
    done
    return 1
}

# ---------- exporter: maps src[0..3] into VM 257 slots [0..3] ----------
cat > "$T/export.asm" <<'EOF'
    ; fill the MAP block's src_off and len words: the payload is one 8-byte word
    ; per field, so each gets its own store.
    LDI A, src
    ST A, srcp
    LDI A, 16
    ST A, slen
    LDI A, mb
    SEND
    ; wait for the host's MAP answer (one message)
    LDI A, 0
    ST A, msgs
w1:
    LD A, msgs
    LDI B, 1
    CMP A, B
    JZ mapped
    IDLE
    JMP w1
mapped:
    LDI A, gob
    SEND
    ; wait for the reader's "done", then look at our own memory
    LDI A, 0
    ST A, msgs
w2:
    LD A, msgs
    LDI B, 1
    CMP A, B
    JZ check
    IDLE
    JMP w2
check:
    LD A, w6
    LDI B, 0x5AA5
    CMP A, B
    JNZ fail
    LDI A, yblk
    SEND
    HALT
fail:
    LDI A, nblk
    SEND
    HALT

    SECTION INTERRUPT
INTHANDLER0:
    CALL onmsg
    IRET
    ENDSECTION

; one message = msgs + 1. Touches A only: the frame saves/restores A, but B and
; D belong to the interrupted code.
onmsg:
    LD A, msgs
    INC A
    ST A, msgs
    RET

    .data
; Two words in the exporter's own memory: the reader reads the first through
; slot 0 and writes the second through slot 8. A word is 64 bits, so both the
; variables and the SEND blocks are .word rows.
src:
    .word 0xBEEF
w6:
    .word 0
msgs:
    .word 0
; SEND block: target 1 (host), msg 11 (MEM), len 40, then one word per field:
;             kind 1 (MAP), dst_vm 257, dst_off 0, src_off (patched), len 16
mb:
    .word 1
    .word 11
    .word 40
    .word 1
    .word 257
    .word 0
srcp:
    .word 0
slen:
    .word 16
; "go" to VM 257: msg 7, no payload
gob:
    .word 257
    .word 7
    .word 0
; PRINT 'Y' / 'N'
yblk:
    .word 1
    .word 2
    .word 1
    .byte 0x59
nblk:
    .word 1
    .word 2
    .word 1
    .byte 0x4E
EOF

# ---------- reader: FAR section of 16 bytes, reads word 0 and writes word 8 ----------
cat > "$T/user.asm" <<'EOF'
; #FARSIZE 16
    ; wait for the exporter's "go" (one message), checking BEFORE idling so an
    ; early message is not lost
    LDI A, 0
    ST A, msgs
w1:
    LD A, msgs
    LDI B, 1
    CMP A, B
    JZ go
    IDLE
    JMP w1
go:
    FARLD A, 0
    LDI B, 0xBEEF
    CMP A, B
    JNZ bad
    LDI A, ablk
    SEND
    LDI A, 0x5AA5
    FARST A, 8
    LDI A, bblk
    SEND
    LDI A, doneb
    SEND
    ; release the mapping, then report it
    LDI A, ub
    SEND
    LDI A, ublk
    SEND
    HALT
bad:
    LDI A, xblk
    SEND
    HALT

    SECTION INTERRUPT
INTHANDLER0:
    CALL onmsg
    IRET
    ENDSECTION

onmsg:
    LD A, msgs
    INC A
    ST A, msgs
    RET

    .data
msgs:
    .word 0
; PRINT 'A' / 'B' / 'X' / 'U'
ablk:
    .word 1
    .word 2
    .word 1
    .byte 0x41
bblk:
    .word 1
    .word 2
    .word 1
    .byte 0x42
xblk:
    .word 1
    .word 2
    .word 1
    .byte 0x58
ublk:
    .word 1
    .word 2
    .word 1
    .byte 0x55
; UNMAP block: target 1, msg 11, len 40, kind 2, dst_vm 257, dst_off 0, src 0, len 16
ub:
    .word 1
    .word 11
    .word 40
    .word 2
    .word 257
    .word 0
    .word 0
    .word 16
; "done" to VM 256: msg 7
doneb:
    .word 256
    .word 7
    .word 0
EOF

build "$T/export.asm" "$T/export"
build "$T/user.asm" "$T/user"

# the reader's bin must carry the FAR length, or no section is created at all
FARLEN=$($PY ../../scripts/dbinfo.py "$TW/user.bin" far_len | cut -d= -f2)
if [ "$FARLEN" = "16" ]; then
    ok "the reader's bin records a 16-byte FAR section (DB6 far_len)"
else
    bad "far_len is '$FARLEN', want 16"
fi

kill_davm; sleep 1
./build/davm$EXE "$T/export.bin@1" "$T/user.bin@1" > "$T/far.log" 2> "$T/far.err" &
P=$!
waitfor "$T/far.log" "Y" 50 || true
sleep 1
kill "$P" 2>/dev/null || true
sleep 1
kill_davm

grep -q "status 0" "$T/far.err" && ok "host applied the MAP (status 0)" || bad "MAP was refused"
grep -q "FAR section: 16 slots" "$T/far.err" && ok "the reader got a 16-byte FAR section" || bad "no FAR section created"
grep -q "A" "$T/far.log" && ok "FARLD read 0xBEEF out of the exporter's memory" || bad "FARLD read the wrong value"
grep -q "B" "$T/far.log" && ok "FARST wrote through the mapping" || bad "FARST did not run"
grep -q "U" "$T/far.log" && ok "UNMAP ran" || bad "UNMAP did not run"
grep -q "kind=2 .*status 0" "$T/far.err" && ok "host applied the UNMAP (status 0)" || bad "UNMAP was refused"
grep -q "Y" "$T/far.log" && ok "the exporter sees the reader's write in its own memory" || bad "the write did not reach the exporter"
grep -q "X" "$T/far.log" && bad "the reader reported a bad value" || true
grep -qi "not mapped\|no FAR section\|beyond the section" "$T/far.err" && bad "a FAR access faulted" || true

# ---------- a FAR access with nothing mapped must FAULT (and stop the VM) ----------
cat > "$T/nomap.asm" <<'EOF'
; #FARSIZE 16
    FARLD A, 0
    HALT
EOF
build "$T/nomap.asm" "$T/nomap"
./build/davm$EXE "$T/nomap.bin@1" > "$T/nomap.log" 2> "$T/nomap.err" &
P=$!
waitfor "$T/nomap.err" "not mapped" 25
kill "$P" 2>/dev/null || true
sleep 1
kill_davm
grep -q "slot 0 is not mapped" "$T/nomap.err" && ok "an unmapped slot faults" || bad "an unmapped access was not reported"

# ---------- a MAP at a VM without a FAR section (or a dead id) is refused ----------
# export.bin alone: VM 257 does not exist, so the host answers status 2 and the
# guest never gets its "mapped" message - the node is killed after the check.
./build/davm$EXE "$T/export.bin@1" > "$T/alone.log" 2> "$T/alone.err" &
P=$!
waitfor "$T/alone.err" "status 2" 25 || true
kill "$P" 2>/dev/null || true
sleep 1
kill_davm
grep -q "status 2" "$T/alone.err" && ok "a MAP to a missing VM is refused" || bad "a MAP to a missing VM was not refused"

echo
if [ $FAILS -eq 0 ]; then echo "ALL FAR TESTS PASSED"; else echo "$FAILS FAILURE(S)"; exit 1; fi
