#!/bin/bash
# mk_runtime.sh <out.asm|out.obj> - build the guest runtime for the x86 tests.
#
# The runtime is DASIC source with exactly one copy (dasic/runtime/runtime.dasic):
# dasic compiles it and dasm assembles the result, so this tree never carries a
# second copy of the runtime text. The .asm form is for tests that hand a runtime
# path to the python harness.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
OUT="${1:-}"
[ -n "$OUT" ] || { echo "usage: mk_runtime.sh <out.asm|out.obj>" >&2; exit 2; }
DASIC="${DASIC:-$REPO/dasic}"
DASM="${DASM:-$REPO/dasm}"
[ -d "$DASIC" ] && DASIC="$DASIC/build/dasic"
[ -d "$DASM" ] && DASM="$DASM/build/dasm"
ASM="$OUT"
case "$OUT" in
    *.obj) ASM="${OUT%.obj}.asm" ;;
esac
mkdir -p "$(dirname "$OUT")"
# dasic and dasm are native Windows programs on this host: hand them "D:/..."
# paths, not the "/d/..." spelling of the shell. Doing it here (instead of
# relying on the MSYS runtime's argument conversion) keeps the script working
# when it is started from a plain sh, a make rule or a test runner.
native() {
    if command -v cygpath >/dev/null 2>&1; then cygpath -m "$1"; else printf '%s\n' "$1"; fi
}
"$DASIC" "$(native "$REPO/dasic/runtime/runtime.dasic")" "$(native "$ASM")"
case "$OUT" in
    *.obj) "$DASM" "$(native "$ASM")" -o "$(native "$OUT")" ;;
esac
