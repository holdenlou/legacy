#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# MEM GROW (msg 11 kind 3): the ONLY way a VM's data window grows.
#
#   - a guest asks for 16 KB, gets it, and then runs a 6 KB stack frame that
#     cannot fit the initial 4 KB window;
#   - the same call WITHOUT the request stops the VM with
#     "stack full (use MEM GROW)": no instruction grows on demand any more;
#   - a foreign dst_vm, a size that is not larger, and a size past the platform
#     ceiling (DAVM_MEM_LIMIT) are refused with status 1 / 7 / 7.
#
# The assertions (including the node's own [mem] log lines) live in
# tests/test_mem_grow.py.
set -e
mkdir -p build/test-tmp

export PATH=/mingw64/bin:/usr/bin:$PATH
cd "$(dirname "$0")"
# Native binaries carry .exe on Windows; every run below uses this suffix.
EXE=$([ -f build/davm.exe ] && echo .exe)
HERE=$(pwd)

T=build/test-tmp/memgrow_rt
rm -rf "$T" && mkdir -p "$T"
"$RT_MK" "$T/runtime.asm"

python3 tests/test_mem_grow.py \
    --exe ./build/davm-cluster-server$EXE \
    --dasic ../../dasic/build/dasic \
    --dasm ../../dasm/build/dasm \
    --dlink ../../dasm/build/dlink \
    --runtime "$T/runtime.asm" \
    --lib "$(cd ../../dasic/runtime && pwd)/message.dasic" \
    "$@"
