#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# TCP debugger end-to-end test:
#   multi-VM isolation, regs, pause, single-step, breakpoint, continue, detach.
set -e
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)
make

DASIC=../../dasic/build/dasic
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink
RUNTIME="$T/runtime.asm"
mkdir -p build/test-tmp && T=$(mktemp -d build/test-tmp/tXXXXXX)
DAVM_PID=""
trap 'rm -rf "$T"; [ -n "$DAVM_PID" ] && kill "$DAVM_PID" 2>/dev/null || true' EXIT

# busy-loop program (nested loops, runs forever until killed)
cat > "$T/busy.dasic" <<'EOF'
MODE ADVANCE
DIM I AS INT ;outer loop counter
DIM J AS INT ;inner loop counter
FUNCTION MAIN() RETURNS INT
;busy loop for debugging
;RETURN: 0
BEGIN
LET I = 0
OUTER:
    LET J = 0
    INNER:
        LET J = J + 1
        IF J < 60000 THEN GOTO INNER
    LET I = I + 1
    GOTO OUTER
END
EOF
"$DASIC" "$T/busy.dasic" "$T/busy.asm"
"$DASM" "$T/busy.asm" -o "$T/busy.obj"
"$RT_MK" "$RUNTIME"
"$DASM" "$RUNTIME" -o "$T/runtime.obj"
"$DLINK" "$T/busy.obj" "$T/runtime.obj" -o "$T/busy.bin"

PORT=8765
./build/davm$EXE --debug-port $PORT "$T/busy.bin" "$T/busy.bin" &
DAVM_PID=$!
sleep 1

exec 3<>/dev/tcp/127.0.0.1/$PORT
read -r -t 2 banner <&3
echo "BANNER: $banner"

send() { echo "$1" >&3; }
recv() { read -r -t 3 "$1" <&3; }

# T0: list VMs + query one VM (read-only, must not affect run state)
send "vms"; recv r0; echo "T0 vms[0]: $r0"
           recv r1; echo "T0 vms[1]: $r1"
           recv re; echo "T0 vms[end]: [$re]"   # empty-line end marker
send "vm 257"; recv r; echo "T0 vm1:    $r"
send "vm 355"; recv r; echo "T0 vm99:   $r"

# T1: select + regs (VM running -> "running")
send "select 256"; recv r; echo "T1 select0: $r"
send "regs";    recv r; echo "T1 regs:    $r"

# T2: pause then regs (parked -> PC/regs)
send "pause"; recv r; echo "T2 pause:   $r"
sleep 0.3
send "regs";  recv r; echo "T2 regs:    $r"
PC=$(echo "$r" | grep -oE 'PC=0x[0-9a-fA-F]+' | cut -d= -f2)
[ -n "$PC" ] || { echo "FAIL: no PC in regs output"; exit 1; }
echo "T2 parked PC = $PC"

# T3: single-step exactly one instruction
send "sa"; recv r; echo "T3 sa:      $r"

# T4: breakpoint at the parked PC, then continue (loop returns to it)
send "b $PC"; recv r; echo "T4 b:       $r"
send "c";     recv r; echo "T4 c:       $r"

# T5: VM isolation (VM 1 independent)
send "select 257"; recv r; echo "T5 select1: $r"
send "regs";     recv r; echo "T5 regs1:   $r"

# T6: invalid VM id
send "select 355"; recv r; echo "T6 select99: $r"

# T8: start VMs via debugger (bin transfer + dynamic launch, debug enabled)
BIN_SIZE=$(wc -c < "$T/busy.bin")
send "start dyn.bin 2 1 $BIN_SIZE"; recv r; echo "T8 start-ok: $r"
cat "$T/busy.bin" >&3
recv r; echo "T8 started:  $r"
send "vm 258"; recv r; echo "T8 vm2:      $r"
send "vm 259"; recv r; echo "T8 vm3:      $r"
# debug the dynamically-started VM (debug=1 -> breakpoint/step usable)
send "select 258"; recv r; echo "T8 select2:  $r"
send "pause";    recv r; echo "T8 pause:    $r"
sleep 0.3
send "regs";     recv r; echo "T8 regs:     $r"

# T9: start with debug disabled (runs normally, no debug parking)
send "start nodbg.bin 1 0 $BIN_SIZE"; recv r; echo "T9 start-ok: $r"
cat "$T/busy.bin" >&3
recv r; echo "T9 started:  $r"
send "vm 260"; recv r; echo "T9 vm4:      $r"

# T10: start with bad params. A negative size is the stable "impossible bin"
# here: davm64's ceiling is DAVM_BIN_MAX (3 GB), so a 1 MB image is legitimate
# and the node would sit waiting for its bytes.
send "start bad.bin 0 1 0";     recv r; echo "T10 bad:     $r"
send "start bad.bin 1 1 -1";    recv r; echo "T10 bad2:    $r"

# T7: detach -> VMs keep running
send "q"; recv r; echo "T7 q:       $r"
exec 3<&-

sleep 0.5
if kill -0 "$DAVM_PID" 2>/dev/null; then
    echo "PASS: VMs still running after debugger detach"
else
    echo "FAIL: davm exited after detach"
    exit 1
fi

kill "$DAVM_PID" 2>/dev/null || true
echo "== TCP DEBUGGER TESTS DONE =="
