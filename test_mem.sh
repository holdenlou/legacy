#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# Verify sections + mem commands: section list, hex read, boundary/error handling.
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/memtest
rm -rf "$T" && mkdir -p "$T"

# A program with a global variable (DIM outside main) so data/var section is non-empty.
cat > "$T/m.dasic" <<'EOF'
MODE ADVANCE
DIM I AS INT ;global counter
FUNCTION MAIN() RETURNS INT
;mem test busy loop
;RETURN: 0
BEGIN
LET I = 0
L: LET I = I + 1
IF I < 60000 THEN GOTO L
END
EOF
../../dasic/build/dasic "$T/m.dasic" "$T/m.asm"
../../dasm/build/dasm "$T/m.asm" -o "$T/m.obj"
"$RT_MK" "$T/r.obj"
../../dasm/build/dlink "$T/m.obj" "$T/r.obj" -o "$T/m.bin"
SIZE=$(wc -c < "$T/m.bin")

kill_davm() {
    if command -v pkill >/dev/null 2>&1; then
        pkill -f 'build/davm$EXE' 2>/dev/null || true
    else
        powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true
    fi
}

kill_davm
sleep 1
./build/davm$EXE --debug-port 8768 &
DPID=$!
sleep 1

exec 3<>/dev/tcp/127.0.0.1/8768
read -r banner <&3
echo "BANNER: $banner"

echo "start m.bin 1 1 $SIZE" >&3
read -r ok <&3
cat "$T/m.bin" >&3
read -r result <&3
echo "start-result: $result"

echo "=== sections 256 ==="
echo "sections 256" >&3
while IFS= read -r -t 2 line <&3; do
    [ -z "$line" ] && break
    echo "  $line"
done

mem_read() {
    echo "mem 256 $1 $2 $3" >&3
    read -r -t 2 r1 <&3
    echo "mem $1 $2 $3 => $r1"
    if [ "${r1:0:2}" = "OK" ]; then
        read -r -t 2 r2 <&3
        echo "  hex: $r2"
    fi
}

echo "=== mem reads ==="
mem_read code 0 16
mem_read data 0 8
mem_read heap 0 8
mem_read stack 0 8

echo "=== mem errors ==="
mem_read bogus 0 8
mem_read code 9999 16
mem_read code 0 99999
echo "mem 355 code 0 8" >&3; read -r r <&3; echo "bad-vm: $r"

exec 3<&-
kill "$DPID" 2>/dev/null || true
echo "MEM TEST DONE"
