#!/usr/bin/env bash
RT_MK="$(cd "$(dirname "$0")" && pwd)/mk_runtime.sh"
set -euo pipefail

export PATH="/mingw64/bin:/usr/bin:$PATH"
cd "$(dirname "$0")"

T=/tmp/bench
rm -rf "$T"
mkdir -p "$T"

if (($#)); then
    VMS=("$@")
else
    VMS=(100 500 1000 5000)
fi

WORKERS=8
BATCH=500

cat > "$T/b.dasic" <<'EOF'
MODE ADVANCE
DIM I AS INT ;counter
FUNCTION MAIN() RETURNS INT
;bench workload
;RETURN: 0
BEGIN
LET I = 0
L: LET I = I + 1
IF I < 50000 THEN GOTO L
END
EOF

../../dasic/build/dasic "$T/b.dasic" "$T/b.asm"
../../dasm/build/dasm "$T/b.asm" -o "$T/b.obj"
"$RT_MK" "$T/r.obj"
../../dasm/build/dlink "$T/b.obj" "$T/r.obj" -o "$T/b.bin"

BIN="$T/b.bin"

run_bench() {
    local n="$1"
    local outfile="$2"
    shift 2
    /usr/bin/time -f '%e %M' -o "$outfile" \
        ./build/davm "$@" "$BIN@$n" >/dev/null
}

read_metrics() {
    local file="$1"
    read -r METRIC_TIME METRIC_RSS < "$file"
    if [[ ! "$METRIC_TIME" =~ ^[0-9]+([.][0-9]+)?$ ||
          ! "$METRIC_RSS" =~ ^[0-9]+$ ]]; then
        echo "Invalid timing data:" >&2
        cat "$file" >&2
        return 1
    fi
}

calc_speedup() {
    awk -v a="$1" -v b="$2" 'BEGIN {
        if (a > 0 && b > 0) printf "%.2fx", a / b;
        else printf "N/A";
    }'
}

echo "=== DAVM execution-mode benchmark (workers=$WORKERS batch=$BATCH) ==="
printf '%-8s | %-23s | %-23s | %-8s\n' \
    "VMs" "1:1 (time / RSS)" "threadpool (time / RSS)" "speedup"
printf '%s\n' '---------+-------------------------+-------------------------+---------'

for N in "${VMS[@]}"; do
    if [[ ! "$N" =~ ^[1-9][0-9]*$ ]]; then
        echo "Invalid VM count: $N" >&2
        exit 1
    fi

    echo "Running $N VMs..." >&2

    run_bench "$N" "$T/bench1.time" --mode 1:1
    read_metrics "$T/bench1.time"
    T1="$METRIC_TIME"
    M1="$METRIC_RSS"

    run_bench "$N" "$T/bench2.time" \
        --mode threadpool --workers "$WORKERS" --batch "$BATCH"
    read_metrics "$T/bench2.time"
    T2="$METRIC_TIME"
    M2="$METRIC_RSS"

    SP="$(calc_speedup "$T1" "$T2")"
    printf '%-8s | %7ss %6sKB         | %7ss %6sKB         | %-8s\n' \
        "$N" "$T1" "$M1" "$T2" "$M2" "$SP"
done

echo
echo "Throughput (VMs/sec) and per-VM latency (us) at largest scale:"
LAST="${VMS[${#VMS[@]}-1]}"

run_bench "$LAST" "$T/bench1.time" --mode 1:1
read_metrics "$T/bench1.time"
T1="$METRIC_TIME"

run_bench "$LAST" "$T/bench2.time" \
    --mode threadpool --workers "$WORKERS" --batch "$BATCH"
read_metrics "$T/bench2.time"
T2="$METRIC_TIME"

awk -v n="$LAST" -v t1="$T1" -v t2="$T2" 'BEGIN {
    if (t1 <= 0 || t2 <= 0) {
        print "WARNING: elapsed time is zero; statistics are unreliable."
        exit 1
    }
    printf "  1:1        throughput=%.0f VM/s   latency=%.1f us/VM\n", n/t1, t1*1e6/n
    printf "  threadpool throughput=%.0f VM/s   latency=%.1f us/VM\n", n/t2, t2*1e6/n
}'
