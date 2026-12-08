#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# x86 Linux 端到端测试：dasic → 编译链 → davm 运行验证
set -e
cd "$(dirname "$0")"
./setup.sh
make

DASIC=../../dasic
DASM=../../dasm
BUILD=build_test
rm -rf "$BUILD"
mkdir -p "$BUILD"

# 测试 1:hello world
echo "== 1. hello world =="
printf 'MODE ADVANCE\nPRINT "Hello, World!\\n"\nEND\n' > "$BUILD/hello.dasic"
"$DASIC/build/dasic" "$BUILD/hello.dasic" "$BUILD/hello.asm"
"$DASM/build/dasm" "$BUILD/hello.asm" -o "$BUILD/hello.obj"
"$RT_MK" "$BUILD/runtime.obj"
"$DASM/build/dlink" "$BUILD/hello.obj" "$BUILD/runtime.obj" -o "$BUILD/hello.bin"
OUT=$(./build/davm "$BUILD/hello.bin")
echo "$OUT"
echo "$OUT" | grep -q "Hello, World!" && echo "== 通过:hello world ==" || exit 1


echo "== 全部测试通过 =="
