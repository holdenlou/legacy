#!/bin/bash
# Nested-interrupt test: FLAG.IN_IRQ / FLAG.IRQ_EN with STI / CTI.
#
# The handler acknowledges every level (msg 21 to the sender) and the sender
# only sends the next message once acknowledged, so the test does not depend on
# timing: the message lands while that level is running, and it is queued or
# nests purely because of IRQ_EN.
#   SCEN 0: IRQ entry clears IRQ_EN and the handler never sets it -> AaAaAa
#   SCEN 1: handler does STI -> the next message preempts it -> ABCcba
#   SCEN 2: handler does STI then CTI -> CTI closes the window again -> AaAaAa
set -e
mkdir -p build/test-tmp

cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)
ROOT=$(pwd)
DASIC=../../dasic/build/dasic
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
T=build/test-tmp/nested_irq
FAILS=0

ok()  { echo "PASS: $1"; }
bad() { echo "FAIL: $1"; FAILS=$((FAILS + 1)); }

rm -rf "$T" && mkdir -p "$T"
make -s
./mk_runtime.sh "$T/rt.obj" > /dev/null

cat > "$T/handler.dasic" <<'EOF'
MODE EXPERT
DEFINE SCEN 0
DIM DEPTH AS INT ; nesting depth
DIM HI AS INT ; delay inner
DIM HO AS INT ; delay outer
DIM BR AS INT ; helper result
DIM O AS INT ; keep-alive outer
DIM K AS INT ; keep-alive inner
DIM CNT AS INT ; messages seen
DIM MB[3] AS INT ; ack block: target, msg id, len

FUNCTION H(ID AS INT, MP AS INT) RETURNS INT
;SUMMARY: print the level letter, optionally STI/CTI, ack the sender, burn time
;PARAM ID: message id
;PARAM MP: message address
;RETURN: 0
BEGIN
    LET CNT = CNT + 1
    LET DEPTH = DEPTH + 1
    IF DEPTH = 1 THEN GOTO IN1
    IF DEPTH = 2 THEN GOTO IN2
    IF DEPTH = 3 THEN GOTO IN3
    PRINT "X"
    GOTO NEST
IN1:
    PRINT "A"
    GOTO NEST
IN2:
    PRINT "B"
    GOTO NEST
IN3:
    PRINT "C"
NEST:
    IF SCEN = 0 THEN GOTO NOSTI
    ASM
        STI
    ENDASM
    IF SCEN = 2 THEN GOTO DOCTI
    GOTO NOSTI
DOCTI:
    ASM
        CTI
    ENDASM
NOSTI:
    ; tell the sender this level exists, then stay busy while it sends
    LET MB[0] = 257
    LET MB[1] = 21
    LET MB[2] = 0
    SEND(REF MB[0])
    LET HO = 0
DL:
    LET HI = 0
DI:
    LET HI = HI + 1
    IF HI < 10000 THEN GOTO DI
    LET HO = HO + 1
    IF HO < 60 THEN GOTO DL
    IF DEPTH = 1 THEN GOTO OUT1
    IF DEPTH = 2 THEN GOTO OUT2
    IF DEPTH = 3 THEN GOTO OUT3
    PRINT "x"
    GOTO OUTD
OUT1:
    PRINT "a"
    GOTO OUTD
OUT2:
    PRINT "b"
    GOTO OUTD
OUT3:
    PRINT "c"
OUTD:
    LET DEPTH = DEPTH - 1
    RETURN 0
END

LET BR = REGMSG(20, H)
PRINT "R"
; stay executing until all three arrived
LET O = 0
KEEP:
    IF CNT >= 3 THEN GOTO KEND
    LET K = 0
KI:
    LET K = K + 1
    IF K < 20000 THEN GOTO KI
    LET O = O + 1
    IF O < 400 THEN GOTO KEEP
KEND:
END
EOF

cat > "$T/sender.dasic" <<'EOF'
MODE EXPERT
DIM M[3] AS INT ; target, msg id, payload length
DIM ACK AS INT ; levels acknowledged by the handler
DIM O AS INT ; ack wait outer
DIM K AS INT ; ack wait inner
DIM BR AS INT ; REGMSG result

FUNCTION S(ID AS INT, MP AS INT) RETURNS INT
;SUMMARY: count the handler's acknowledgements
;PARAM ID: message id
;PARAM MP: message address
;RETURN: 0
BEGIN
    LET ACK = ACK + 1
    RETURN 0
END

LET BR = REGMSG(21, S)
LET M[0] = 256
LET M[1] = 20
LET M[2] = 0
SEND(REF M[0])
LET O = 0
W1:
    IF ACK >= 1 THEN GOTO S2
    LET K = 0
K1:
    LET K = K + 1
    IF K < 20000 THEN GOTO K1
    LET O = O + 1
    IF O < 400 THEN GOTO W1
S2:
SEND(REF M[0])
LET O = 0
W2:
    IF ACK >= 2 THEN GOTO S3
    LET K = 0
K2:
    LET K = K + 1
    IF K < 20000 THEN GOTO K2
    LET O = O + 1
    IF O < 400 THEN GOTO W2
S3:
SEND(REF M[0])
END
EOF

build() {
    sed "s/^DEFINE SCEN .*/DEFINE SCEN $1/" "$T/handler.dasic" > "$T/h$1.dasic"
    grep -q "^DEFINE SCEN $1$" "$T/h$1.dasic" || { echo "cannot set SCEN"; exit 1; }
    "$DASIC" "$T/h$1.dasic" "$T/h$1.asm" > /dev/null
    "$DASM"  "$T/h$1.asm" -o "$T/h$1.obj" > /dev/null
    "$DLINK" "$T/h$1.obj" "$T/rt.obj" -o "$T/h$1.bin" > /dev/null
}

"$DASIC" "$T/sender.dasic" "$T/sender.asm" > /dev/null
"$DASM"  "$T/sender.asm" -o "$T/sender.obj" > /dev/null
"$DLINK" "$T/sender.obj" "$T/rt.obj" -o "$T/sender.bin" > /dev/null

run_case() {
    local out
    out=$( cd "$T" && QT_QPA_PLATFORM=offscreen DAVM_DISPLAY_WINDOW=0 timeout 180 \
           "$ROOT/build/davm$EXE" "h$1.bin" sender.bin 2> "err$1.log" | tr -d '\r\n' )
    if printf '%s' "$out" | grep -q "$2"; then
        ok "SCEN=$1 trace $2"
    else
        bad "SCEN=$1 expected $2, got [$out]"
    fi
    if [ -n "$3" ] && printf '%s' "$out" | grep -q "$3"; then
        bad "SCEN=$1 nested although nesting is off ([$out])"
    fi
    grep -q "\[far\]\|overflow" "$T/err$1.log" && bad "SCEN=$1 runtime errors" || true
}

build 0
build 1
build 2

run_case 0 "AaAaAa" "AB"
run_case 1 "ABCcba" ""
run_case 2 "AaAaAa" "AB"

echo
if [ "$FAILS" -eq 0 ]; then
    echo "test_nested_irq: PASS"
else
    echo "test_nested_irq: $FAILS failure(s)"
    exit 1
fi
