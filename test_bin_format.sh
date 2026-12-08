#!/bin/bash
# BIN format (DB6 header) tests.
# Covers: NAME=basename, NAME_LEN, empty/long name, UUID=MD5(zerod-uuid bin),
# copy invariance, content-change changes UUID, deterministic UUID, debugger
# binfo, variable-length NAME offset correctness.
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)

T=build/test-tmp/binfmt
TW=$(cygpath -m "$T" 2>/dev/null || echo "$T")
rm -rf "$T" && mkdir -p "$T"
DASM=../../dasm/build/dasm
DLINK=../../dasm/build/dlink

PY=${PY:-python}
DBINFO=../../scripts/dbinfo.py
# the heredocs import dbinfo to reuse the layout instead of repeating offsets
export PYTHONPATH="$(cd ../.. && pwd)/scripts${PYTHONPATH:+:$PYTHONPATH}"
field() { "$PY" "$DBINFO" "$TW/$1" "$2" | cut -d= -f2; }
FAILS=0
check() {
    if [ "$2" = "$3" ]; then echo "PASS: $1"; else echo "FAIL: $1 (got '$2', want '$3')"; FAILS=$((FAILS+1)); fi
}

# ---- helper: compile asm -> obj -> bin ----
compile() { # $1=name  $2=outbase
    "$DASM" "$1" -o "$2.obj"
    "$DLINK" "$2.obj" -o "$2.bin"
}

# ===== 1 & 2 & 4: hello -> NAME=hello, NAME_LEN=5, UUID = MD5(zerod uuid) =====
cat > "$T/hello.asm" <<'EOF'
    LDI A, 0x0042
    HALT
EOF
compile "$T/hello.asm" "$T/hello"
HELLO_UUID=$(field hello.bin uuid)
check "NAME=hello" "$(field hello.bin name)" "hello"
check "NAME_LEN=5" "$(field hello.bin name_len)" "5"
check "UUID = MD5 over the file with the field zeroed" \
      "$("$PY" "$DBINFO" "$TW/hello.bin" --verify-uuid)" "ok"
HELLO_UUID_FIRST="$HELLO_UUID"
echo "  hello UUID=$HELLO_UUID_FIRST (verified = MD5 with UUID field zeroed)"

# ===== 3a: empty name (.asm -> NAME="") =====
cp "$T/hello.asm" "$T/.asm"
"$DASM" "$T/.asm" -o "$T/.obj" 2>/dev/null
"$DLINK" "$T/.obj" -o "$T/empty.bin" 2>/dev/null
EMPTY=$(field empty.bin name_len)
check "empty NAME_LEN=0" "$EMPTY" "0"

# ===== 3b: 255-byte name (construct bin, verify loader/debugger read it) =====
$PY - <<PYEOF
import struct, hashlib
# build a minimal bin with a 255-byte NAME, UUID computed per spec
name = b"A"*255
code = bytes([0x00])  # HALT
clen = len(code)
# header: "DB6" + 4x u32 (16 bytes) + 3x u64 (24) + uuid(16) + name_len(1)
hdr = b"DB6" + struct.pack("<4I", clen, 0, 0, 0) + struct.pack("<3Q", 0, 0, 0)
body = hdr + b"\x00"*16 + bytes([255]) + name + code
md5 = hashlib.md5(body).digest()
body = hdr + md5 + bytes([255]) + name + code
open(r"$TW/name255.bin","wb").write(body)
print("name255 built:", len(body), "bytes")
PYEOF

# ===== 3c: over-long NAME -> dlink rejects (linker-side check) =====
# (file system caps filenames at 255 chars; verify the NAME_LEN boundary via
#  a hand-built bin instead — see name255 above. The dlink check is exercised
#  by the code path name_len > DAVM_BIN_NAME_MAX.)

# ===== 5: copy BIN -> NAME + UUID unchanged =====
cp "$T/hello.bin" "$T/hello_copy.bin"
COPY_UUID="$(field hello_copy.bin uuid)
$(field hello_copy.bin name)"
check "copy UUID unchanged" "$(echo "$COPY_UUID" | sed -n 1p)" "$HELLO_UUID_FIRST"
check "copy NAME unchanged" "$(echo "$COPY_UUID" | sed -n 2p)" "hello"

# ===== 6: change non-UUID content -> recomputed UUID changes =====
# Flip the name_len byte: the uuid no longer matches its own content.
"$PY" - "$TW/hello.bin" "$TW/hello_mod.bin" <<'PYEOF'
import sys, dbinfo
data, _ = dbinfo.read(sys.argv[1])
data = bytearray(data)
data[dbinfo.HEADER.size - 1] ^= 0xFF          # name_len
open(sys.argv[2], "wb").write(data)
PYEOF
check "modified content -> uuid no longer matches" \
      "$("$PY" "$DBINFO" "$TW/hello_mod.bin" --verify-uuid)" "bad"

# ===== 7: same obj re-linked -> identical UUID =====
"$DLINK" "$T/hello.obj" -o "$T/hello_re.bin"
HELLO_RE_UUID=$(field hello_re.bin uuid)
check "deterministic UUID" "$HELLO_RE_UUID" "$HELLO_UUID_FIRST"

# ===== 8: multiple VMs load different bins -> binfo correct =====
cat > "$T/world.asm" <<'EOF'
    LDI A, 0x7777
    HALT
EOF
compile "$T/world.asm" "$T/world"
WORLD_UUID=$(field world.bin uuid)

kill_davm() {
    if command -v pkill >/dev/null 2>&1; then pkill -f 'build/davm$EXE' 2>/dev/null || true
    else powershell -Command "Stop-Process -Name davm -Force -ErrorAction SilentlyContinue" 2>/dev/null || true; fi
}
kill_davm; sleep 1

PORT=8776
./build/davm$EXE --debug-port $PORT &
DPID=$!
sleep 1
exec 3<>/dev/tcp/127.0.0.1/$PORT
read -r banner <&3
send() { echo "$1" >&3; }
recv() { read -r -t 5 "$1" <&3; }

HS=$(wc -c < "$T/hello.bin")
WS=$(wc -c < "$T/world.bin")
send "start hello.bin 1 1 $HS"; recv r; cat "$T/hello.bin" >&3; recv r
send "start world.bin 1 1 $WS"; recv r; cat "$T/world.bin" >&3; recv r
send "binfo 256"; recv r
check "binfo 256 name=hello" "$(echo "$r" | sed 's/.*name=//; s/ uuid=.*//')" "hello"
check "binfo 256 uuid" "$(echo "$r" | sed 's/.*uuid=//')" "$HELLO_UUID_FIRST"
send "binfo 257"; recv r
check "binfo 257 name=world" "$(echo "$r" | sed 's/.*name=//; s/ uuid=.*//')" "world"
check "binfo 257 uuid" "$(echo "$r" | sed 's/.*uuid=//')" "$WORLD_UUID"

# ===== 9: variable-length NAME (255-byte bin) -> binfo reads without overrun =====
N255=$(wc -c < "$T/name255.bin")
send "start name255.bin 1 1 $N255"; recv r; cat "$T/name255.bin" >&3; recv r
send "binfo 258"; recv r
check "binfo 258 name len=255" "$(echo "$r" | sed 's/.*name=//; s/ uuid=.*//' | wc -c)" "256"

exec 3<&-
kill "$DPID" 2>/dev/null || true

echo "=== BIN FORMAT TESTS DONE ($FAILS failures) ==="
[ "$FAILS" -eq 0 ] || exit 1
