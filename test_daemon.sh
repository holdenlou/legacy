#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# Verify pure debug-backend mode: davm --debug-port <port> with NO initial bin,
# then a debugger starts a VM via `start` (bin upload) and queries it.
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/daemontest
rm -rf "$T" && mkdir -p "$T"

cat > "$T/b.dasic" <<'EOF'
MODE ADVANCE
DIM I AS INT ;counter
FUNCTION MAIN() RETURNS INT
;busy loop for daemon test
;RETURN: 0
BEGIN
LET I = 0
L: LET I = I + 1
IF I < 60000 THEN GOTO L
END
EOF
../../dasic/build/dasic "$T/b.dasic" "$T/b.asm"
../../dasm/build/dasm "$T/b.asm" -o "$T/b.obj"
"$RT_MK" "$T/r.obj"
../../dasm/build/dlink "$T/b.obj" "$T/r.obj" -o "$T/b.bin"
SIZE=$(wc -c < "$T/b.bin")
echo "BIN SIZE=$SIZE"

pkill -f 'build/davm$EXE' 2>/dev/null || true
sleep 1
./build/davm$EXE --debug-port 8766 &
DPID=$!
sleep 1

exec 3<>/dev/tcp/127.0.0.1/8766
read -r banner <&3
echo "BANNER: $banner"

echo "vms" >&3
read -r l1 <&3
echo "vms[1] (expect empty): [$l1]"

echo "start dbg.bin 1 1 $SIZE" >&3
read -r ok <&3
echo "start-ok: $ok"
cat "$T/b.bin" >&3
read -r result <&3
echo "start-result: $result"

echo "vms" >&3
read -r l1 <&3
echo "vms[1]: $l1"
read -r l2 <&3
echo "vms[2] (expect empty end-marker): [$l2]"

echo "select 256" >&3
read -r r <&3
echo "select: $r"
echo "regs" >&3
read -r r <&3
echo "regs: $r"

exec 3<&-
kill "$DPID" 2>/dev/null || true
echo "DAEMON TEST DONE"
