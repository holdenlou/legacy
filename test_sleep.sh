#!/bin/bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
# SLEEP delay service end-to-end, run by `make test` like the other test_*.sh.
#
# The service itself is "the guest sends SLEEP(seconds) and idles; the host only
# counts down and answers with an empty SLEEP_DONE" - it must behave the same on a
# CPU node and on the GPU node, so the test is node-agnostic and this wrapper can
# point it at either binary. The test logic lives in x86linux/tests/test_sleep.py
# (plain DASIC programs calling the runtime's SLEEP).
#
# Every path is derived from this script's own location (never hard-coded), and a
# missing tool is a FAILURE that names the path it tried: a silent skip here
# stays green while testing nothing.
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"          # holds davm/, dasm/, dasic/, davm-imp/
# The cluster node (and its test_sleep.py) live in this tree: the old
# ../cluster-server directory was merged into x86linux.
CLUSTER_SERVER="$HERE"
# Native binaries carry .exe on Windows; the node path below is built from it,
# so it has to exist BEFORE the first use (an unset $EXE made the check look at
# an empty path and report "no cluster node binary at  ").
EXE=""
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) EXE=".exe" ;;
esac
SLEEP_TEST="$CLUSTER_SERVER/tests/test_sleep.py"

DASM="$ROOT/dasm/build/dasm"
DLINK="$ROOT/dasm/build/dlink"
DASIC="$ROOT/dasic/build/dasic"
RUNTIME="$HERE/build/runtime.asm"      # compiled below from dasic/runtime/runtime.dasic

# Tools may carry the Windows .exe suffix: resolve that BEFORE checking, or a
# Windows checkout fails on a path that only lacks the suffix.
resolve() {
    if [ -x "$1" ]; then printf '%s' "$1"
    elif [ -x "$1.exe" ]; then printf '%s' "$1.exe"
    else printf '%s' "$1"; fi
}
# 1) the node under test. Always run the incremental build: an exe that merely
# EXISTS can be older than the sources (a node built before the SLEEP service
# answers "[host] unknown msg_id 4" and every scenario times out), so let make
# decide from timestamps instead of trusting whatever binary is lying there.
echo "test_sleep: building the cluster node (make -C x86linux)"
# `make` is not always on PATH on Windows (MSYS2 ships mingw32-make there), so
# try both before giving up; the build is incremental, so this is cheap.
MAKE=""
for m in make mingw32-make; do
    if command -v "$m" >/dev/null 2>&1; then MAKE="$m"; break; fi
done
if [ -n "$MAKE" ]; then
    if ! "$MAKE" -C "$CLUSTER_SERVER"; then
        echo "test_sleep: make failed - falling back to the existing binary, if any"
    fi
else
    echo "test_sleep: no make/mingw32-make on PATH - using the existing binary, if any"
fi
EXE="$(resolve "$CLUSTER_SERVER/build/davm-cluster-server$EXE")"
if [ ! -x "$EXE" ]; then
    echo "FAILED: no cluster node binary at $EXE (build cluster-server first)"
    exit 1
fi

# 2) the toolchain the test compiles its DASIC programs with
DASM="$(resolve "$DASM")"
DLINK="$(resolve "$DLINK")"
DASIC="$(resolve "$DASIC")"
# The runtime ships as DASIC source; compile it to the asm the harness assembles.
mkdir -p "$(dirname "$RUNTIME")"
"$DASIC" "$ROOT/dasic/runtime/runtime.dasic" "$RUNTIME" ||
    { echo "FAILED: cannot compile $ROOT/dasic/runtime/runtime.dasic"; exit 1; }
for f in "$DASM" "$DLINK" "$DASIC" "$RUNTIME" "$SLEEP_TEST"; do
    [ -e "$f" ] || { echo "FAILED: missing $f (build dasm + dasic first)"; exit 1; }
done

# 3) a python interpreter
PY=""
for c in python3 python; do
    if command -v "$c" >/dev/null 2>&1; then PY="$c"; break; fi
done
if [ -z "$PY" ]; then
    echo "FAILED: neither python3 nor python is on PATH"
    exit 1
fi

# The node listens on localhost only; override the port when it is taken.
#
# MSYS rewrites Unix-looking arguments on their way to a native program (it turned
# /d/src/... into D:/d/src/...), and a native python then cannot open the file it
# was handed. Hand over native paths ourselves when cygpath exists.
native() { if command -v cygpath >/dev/null 2>&1; then cygpath -m "$1"; else printf '%s' "$1"; fi; }

SLEEP_TEST="$(native "$SLEEP_TEST")"
EXE="$(native "$EXE")"
DASM="$(native "$DASM")"
DLINK="$(native "$DLINK")"
DASIC="$(native "$DASIC")"
RUNTIME="$(native "$RUNTIME")"
if command -v cygpath >/dev/null 2>&1; then
    mkdir -p "$CLUSTER_SERVER/build"
    # native python: a /tmp workdir would be created on the current drive's root
    TMPDIR="$(native "$CLUSTER_SERVER/build")"
    export TMPDIR
fi

exec "$PY" "$SLEEP_TEST" \
    --exe "$EXE" \
    --dasic "$DASIC" \
    --dasm "$DASM" \
    --dlink "$DLINK" \
    --runtime "$RUNTIME" \
    --port "${SLEEP_TEST_PORT:-9481}"
