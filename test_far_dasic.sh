#!/bin/bash
# The DASIC side of the FAR section, end to end. VM 256 (hand-written asm) maps
# 94 bytes of its memory into VM 257's FAR slots [0,94); 257 is a DASIC program
# that declares
#
#     DIM MEM AS MB FAR
#
# with MB = {KIND, STATUS, REQID, PORT, IPA..IPD, DLEN, DATA AS BYTE[64]}, reads
# MEM.KIND / MEM.PORT through FAR instructions, writes MEM.STATUS and
# MEM.DATA[0], and 256 sees those writes in its own memory.
set -e
mkdir -p build/test-tmp

cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)
T=build/test-tmp/fardasic
rm -rf "$T" && mkdir -p "$T"
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
DASIC=../../dasic/build/dasic
RT_MK=./mk_runtime.sh
FAILS=0

ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS+1)); }
kill_davm() {
    if command -v pkill >/dev/null 2>&1; then pkill -f 'build/davm$EXE' 2>/dev/null || true
    else powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true; fi
}
waitfor() {
    local i=0
    while [ $i -lt ${3:-50} ]; do
        grep -q "$2" "$1" 2>/dev/null && return 0
        sleep 0.2; i=$((i+1))
    done
    return 1
}

# ---------- exporter (asm): 94 bytes, 8-byte UINT slots {11 22 33 44 ...} ----------
cat > "$T/export.asm" <<'EOF'
    LDI A, src
    ST A, srcp          ; the src_off word of the MAP request
    LDI A, mb
    SEND
; One flag per message id, never a shared counter: the three answers can arrive
; in any order (the reader may register before the host answers the MAP), and a
; counter reset in code races the interrupt that increments it.
w1:                     ; the host's MAP answer (msg 11)
    LD A, f11
    LDI B, 1
    CMP A, B
    JZ mapped
    JMP w1              ; busy-wait: the answer may already have been taken
mapped:
w3:                     ; the reader registered its handler (msg 9)
    LD A, f9
    LDI B, 1
    CMP A, B
    JZ gosend
    JMP w3
gosend:
    LDI A, gob
    SEND
w2:                     ; the reader's ack (msg 7): the writes arrived
    LD A, f7
    LDI B, 1
    CMP A, B
    JZ check
    JMP w2
check:
    LDB A, st
    LDI B, 0xAB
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

onmsg:
    CMP A, 11
    JZ on_m11
    CMP A, 9
    JZ on_m9
    CMP A, 7
    JZ on_m7
    RET
on_m11:
    LDI B, 1
    ST B, f11
    RET
on_m9:
    LDI B, 1
    ST B, f9
    RET
on_m7:
    LDI B, 1
    ST B, f7
    RET

    .data
src:
    .byte 0x11
st:
    .byte 0x22
    .byte 0x33 0x44 0x00 0x00 0x00 0x00 0x00 0x00   ; REQID  (slots 2..9)
    .byte 0x55 0x66 0x00 0x00 0x00 0x00 0x00 0x00   ; PORT   (slots 10..17) = 26197
    .byte 0 0 0 0                                   ; IPA..IPD (slots 18..21)
    .byte 0 0 0 0 0 0 0 0                           ; DLEN   (slots 22..29)
    .byte 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0           ; DATA[64] starts at slot 30
    .byte 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0
    .byte 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0
    .byte 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0
f11:   .byte 0 0 0 0 0 0 0 0   ; the MAP answer arrived
f9:    .byte 0 0 0 0 0 0 0 0   ; the reader's READY arrived
f7:    .byte 0 0 0 0 0 0 0 0   ; the reader's ack arrived
; SEND block: host, MEM(11), len 40, then one 8-byte word per field:
;             kind MAP, dst 257, dst_off 0, src_off (patched), len 94
mb:
    .word 1
    .word 11
    .word 40
    .word 1
    .word 257
    .word 0
srcp:
    .word 0
    .word 94
; "go" to VM 257: msg 7, no payload
gob:
    .byte 0x01 0x01 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x07 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x00 0x00 0x00 0x00 0x00 0x00 0x00 0x00
; PRINT 'Y' / 'N' to the host
yblk:
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x02 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x59
nblk:
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x02 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x01 0x00 0x00 0x00 0x00 0x00 0x00 0x00
    .byte 0x4E
EOF

# ---------- reader (DASIC): DIM MEM AS MB FAR ----------
cat > "$T/reader.dasic" <<'EOF'
MODE EXPERT
STRUCT MB
KIND AS UCHAR
STATUS AS UCHAR
REQID AS UINT
PORT AS UINT
IPA AS UCHAR
IPB AS UCHAR
IPC AS UCHAR
IPD AS UCHAR
DLEN AS UINT
DATA AS BYTE[64]
END STRUCT

DIM MEM AS MB FAR ; the block a peer maps in
DIM GOT AS INT ; 1 = the peer said go
DIM X AS INT ; scratch
DIM IX AS INT ; runtime array index
DIM S AS INT ; a slot computed at run time
DIM SB[3] AS INT ; SEND block
DIM RB[3] AS INT ; READY block for the exporter

FUNCTION ONMSG(ID AS INT, MLEN AS INT) RETURNS INT
;a message arrived
;PARAM ID: message id
;PARAM MLEN: payload length
;RETURN: 0
BEGIN
LET GOT = 1
RETURN 0
END

FUNCTION MAIN() RETURNS INT
;check the mapped block and answer through it
;RETURN: 0
BEGIN
REGMSG(7, ONMSG)
; tell the exporter the handler is registered, so its go cannot be lost
LET RB[0] = 256
LET RB[1] = 9
LET RB[2] = 0
SEND(REF RB)
W1:
IF GOT = 0 THEN GOTO W1
LET X = MEM.KIND
IF X != 17 THEN GOTO BAD
LET X = MEM.PORT
IF X != 26197 THEN GOTO BAD
; REF of a FAR array element with a run-time index: DATA starts at slot 30, so
; element 2 is slot 32. A slot is a number, not an address.
LET IX = 2
LET S = REF(MEM.DATA[IX])
IF S != 32 THEN GOTO BAD
PRINT "R"
PRINT "A"
LET MEM.STATUS = 171
LET MEM.DATA[0] = 205
LET SB[0] = 256
LET SB[1] = 7
LET SB[2] = 0
SEND(REF SB)
PRINT "B"
RETURN 0
BAD:
PRINT "X"
RETURN 0
END
EOF

"$DASM" "$T/export.asm" -o "$T/export.obj" 2>/dev/null
"$DLINK" "$T/export.obj" -o "$T/export.bin" 2>/dev/null

"$DASIC" "$T/reader.dasic" "$T/reader.asm"
"$DASM" "$T/reader.asm" -o "$T/reader.obj" 2>/dev/null
"$RT_MK" "$T/rt.obj" 2>/dev/null
"$DLINK" "$T/reader.obj" "$T/rt.obj" -o "$T/reader.bin" 2>/dev/null

grep -q "FARLD A, 10" "$T/reader.asm" && ok "MEM.PORT is FARLD slot 10" || bad "MEM.PORT did not use FARLD"
grep -q "FARSTBX A, B" "$T/reader.asm" && ok "MEM.DATA[I] uses the register-slot form" || bad "no FARSTBX for MEM.DATA[I]"
grep -q "ADD A, 30" "$T/reader.asm" && ok "REF(MEM.DATA[IX]) computes base 30 + a run-time index" || bad "no run-time slot arithmetic for REF"
# The FAR section length is a header field (far_len, u64 at offset 35), not a
# tail record: DB6 has no record section at all.
FARLEN=$(od -An -t u8 -j 35 -N 8 "$T/reader.bin" | tr -d ' \n')
if [ "$FARLEN" = "94" ]; then
    ok "the reader's bin records a 94-slot FAR section"
else
    bad "bin far_len is '$FARLEN', want 94"
fi

kill_davm; sleep 1
./build/davm$EXE "$T/export.bin@1" "$T/reader.bin@1" > "$T/far.log" 2> "$T/far.err" &
P=$!
waitfor "$T/far.log" "B" 60
sleep 1
kill "$P" 2>/dev/null || true
sleep 1
kill_davm

grep -q "status 0" "$T/far.err" && ok "host applied the 94-byte MAP" || bad "MAP was refused"
grep -q "R" "$T/far.log" && ok "REF(MEM.DATA[IX]) yielded slot 32 for element 2" || bad "REF of a FAR array element gave the wrong slot"
grep -q "A" "$T/far.log" && ok "DASIC read KIND/PORT through the FAR section" || bad "DASIC read the wrong values"
grep -q "B" "$T/far.log" && ok "DASIC wrote STATUS and DATA[0] through it" || bad "DASIC's writes did not go through"
grep -q "Y" "$T/far.log" && ok "the exporter sees the DASIC writes in its own memory" || bad "the writes did not reach the exporter"
grep -q "X" "$T/far.log" && bad "the reader reported a bad value" || true
grep -qi "not mapped\|no FAR section\|beyond the section" "$T/far.err" && bad "a FAR access faulted" || true

echo
if [ $FAILS -eq 0 ]; then echo "ALL DASIC FAR TESTS PASSED"; else echo "$FAILS FAILURE(S)"; exit 1; fi
