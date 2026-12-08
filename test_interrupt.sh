#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# x86 Linux multi-VM preemptive message interrupt test.
#   test 1: preemptive interrupt (receiver busy-waits, does NOT IDLE;
#           the message interrupts it mid-loop)
#   test 2: IDLE as a cheap idle-wait (receiver sleeps, message wakes it)
#   test 3: invalid target VM ID rejected
#   test 4: multiple instances (2 busy receivers + 1 sender, 2 messages)
set -e
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)
make

DASIC=../../dasic/build/dasic
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
mkdir -p build/test-tmp && T=$(mktemp -d build/test-tmp/tXXXXXX)
trap 'rm -rf "$T"' EXIT
RUNTIME="$T/runtime.asm"

compile() { # $1 = name
    "$DASIC" "$T/$1.dasic" "$T/$1.asm"
    "$DASM" "$T/$1.asm" -o "$T/$1.obj"
}
"$RT_MK" "$RUNTIME"
"$DASM" "$RUNTIME" -o "$T/runtime.obj"
link() { # $1 = name
    "$DLINK" "$T/$1.obj" "$T/runtime.obj" -o "$T/$1.bin"
}

# receiver (busy-wait): no IDLE — the preemptive poll must interrupt the loop.
cat > "$T/busyreceiver.dasic" <<'EOF'
MODE EXPERT
DIM GOTMSG AS INT ;received msg id

DIM I AS INT ;loop counter

FUNCTION HANDLER0() RETURNS INT
;Interrupt handler 0: store msg_id (in A) to GOTMSG
;RETURN: 0
BEGIN
ASM
ST A, GOTMSG
ENDASM
END
FUNCTION MAIN() RETURNS INT
;Busy-wait so the message interrupts us mid-loop, then print the msg_id
;RETURN: 0
BEGIN
LET I = 0
WAITLOOP:
    LET I = I + 1
    IF I < 50000 THEN GOTO WAITLOOP
PRINT GOTMSG
END
ASM
SECTION INTERRUPT
INTHANDLER0:
    CALL HANDLER0
    IRET
ENDSECTION
ENDASM
EOF
compile busyreceiver
link busyreceiver

# ---------- test 1: preemptive interrupt (receiver never IDLEs) ----------
echo "== test 1: preemptive interrupt (receiver busy-waits, no IDLE) =="
cat > "$T/sender.dasic" <<'EOF'
MODE EXPERT
DIM MSG[3] AS INT ;message block (target, msg_id, msg_len)

DIM PTR AS INT ;address of message block

FUNCTION MAIN() RETURNS INT
;Send msg_id=0 to VM 1
;RETURN: 0
BEGIN
LET MSG[0] = 257
LET MSG[1] = 0
LET MSG[2] = 0
ASM
LDI A, MSG
ST A, PTR
ENDASM
SEND(PTR)
END
EOF
compile sender
link sender
OUT=$(timeout 20 ./build/davm$EXE "$T/sender.bin" "$T/busyreceiver.bin" 2>/dev/null)
echo "$OUT"
echo "$OUT" | grep -q "^0" && echo "PASS: message interrupted the busy-wait (no IDLE needed)" || { echo "FAIL: preemptive interrupt"; exit 1; }

# ---------- test 2: IDLE as cheap idle-wait ----------
echo "== test 2: IDLE idle-wait (receiver sleeps, sender delays) =="
cat > "$T/idlereceiver.dasic" <<'EOF'
MODE EXPERT
DIM GOTMSG AS INT ;received msg id

FUNCTION HANDLER0() RETURNS INT
;Interrupt handler 0: store msg_id (in A) to GOTMSG
;RETURN: 0
BEGIN
ASM
ST A, GOTMSG
ENDASM
END
FUNCTION MAIN() RETURNS INT
;Sleep on IDLE until a message arrives, then print the msg_id
;RETURN: 0
BEGIN
ASM
IDLE
ENDASM
PRINT GOTMSG
END
ASM
SECTION INTERRUPT
INTHANDLER0:
    CALL HANDLER0
    IRET
ENDSECTION
ENDASM
EOF
compile idlereceiver
link idlereceiver
cat > "$T/delaysender.dasic" <<'EOF'
MODE EXPERT
DIM MSG[3] AS INT ;message block

DIM PTR AS INT ;address

DIM I AS INT ;delay counter

FUNCTION MAIN() RETURNS INT
;Delay so the receiver reaches IDLE first, then send msg_id=0
;RETURN: 0
BEGIN
LET I = 0
DELAY:
    LET I = I + 1
    IF I < 20000 THEN GOTO DELAY
LET MSG[0] = 257
LET MSG[1] = 0
LET MSG[2] = 0
ASM
LDI A, MSG
ST A, PTR
ENDASM
SEND(PTR)
END
EOF
compile delaysender
link delaysender
OUT=$(timeout 20 ./build/davm$EXE "$T/delaysender.bin" "$T/idlereceiver.bin" 2>/dev/null)
echo "$OUT"
echo "$OUT" | grep -q "^0" && echo "PASS: IDLE idle-wait delivered the message" || { echo "FAIL: IDLE idle-wait"; exit 1; }

# ---------- test 3: invalid target VM ID ----------
echo "== test 3: invalid target VM ID =="
cat > "$T/badsender.dasic" <<'EOF'
MODE EXPERT
DIM MSG[3] AS INT ;message block

DIM PTR AS INT ;address

FUNCTION MAIN() RETURNS INT
;Send to invalid VM 99
;RETURN: 0
BEGIN
LET MSG[0] = 99
LET MSG[1] = 0
LET MSG[2] = 0
ASM
LDI A, MSG
ST A, PTR
ENDASM
SEND(PTR)
END
EOF
compile badsender
link badsender
OUT=$(timeout 20 ./build/davm$EXE "$T/badsender.bin" 2>&1)
echo "$OUT"
echo "$OUT" | grep -q "invalid target_vm_id" && echo "PASS: invalid VM ID rejected" || { echo "FAIL: invalid VM ID"; exit 1; }

# ---------- test 4: multiple instances ----------
echo "== test 4: 2 busy receivers + 1 sender (2 messages) =="
cat > "$T/multi.dasic" <<'EOF'
MODE EXPERT
DIM MSG[3] AS INT ;message block

DIM PTR AS INT ;address

DIM I AS INT ;delay counter

FUNCTION MAIN() RETURNS INT
;Delay, then send msg_id=0 to VM 0 and msg_id=0 to VM 1
;RETURN: 0
BEGIN
LET I = 0
DELAY:
    LET I = I + 1
    IF I < 20000 THEN GOTO DELAY
LET MSG[0] = 0
LET MSG[1] = 0
LET MSG[2] = 0
ASM
LDI A, MSG
ST A, PTR
ENDASM
SEND(PTR)
LET MSG[0] = 257
SEND(PTR)
END
EOF
compile multi
link multi
OUT=$(timeout 20 ./build/davm$EXE "$T/busyreceiver.bin@2" "$T/multi.bin" 2>/dev/null)
echo "$OUT"
echo "$OUT" | grep -q "^0" && echo "PASS: two busy receivers each handled a message" || { echo "FAIL: multi-instance"; exit 1; }

echo "== ALL INTERRUPT TESTS PASSED =="
