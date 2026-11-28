#!/bin/sh
# bench/ruby.sh [REPS]
#
# Ruby benchmarks under several allocators, medians of REPS runs (default 3):
# optcarrot (--benchmark, fps) and benchmarks from Shopify's yjit-bench (their
# default harness: WARMUP_ITRS warm-up iterations, then >= MIN_BENCH_ITRS
# iterations and >= MIN_BENCH_TIME seconds; median iteration time reported).
#
#   libc      musl mallocng on Alpine        zmalloc   LD_PRELOAD build/libzmalloc.so
#   jemalloc  if /usr/lib/libjemalloc.so.*   mimalloc  if /usr/lib/libmimalloc.so.*
#
# Env: OPTCARROT=/opt/optcarrot  YJIT_BENCH=/opt/yjit-bench
#      BENCHES="optcarrot railsbench lobsters liquid-render activerecord"
#      WARMUP_ITRS=5 MIN_BENCH_ITRS=10 MIN_BENCH_TIME=5  YJIT=1  CPU=2
# yjit-bench benchmarks need their gems installed first (see bench/Dockerfile.ruby).
set -eu
cd "$(dirname "$0")/.."
REPS=${1:-3}
B=${B:-build}
CPU=${CPU:-}
PIN=${CPU:+taskset -c $CPU}
OPTCARROT=${OPTCARROT:-/opt/optcarrot}
YJIT_BENCH=${YJIT_BENCH:-/opt/yjit-bench}
BENCHES=${BENCHES:-"optcarrot railsbench lobsters liquid-render activerecord"}
export WARMUP_ITRS=${WARMUP_ITRS:-5} MIN_BENCH_ITRS=${MIN_BENCH_ITRS:-10} MIN_BENCH_TIME=${MIN_BENCH_TIME:-5}
RUBY_FLAGS=${RUBY_FLAGS:-}; [ "${YJIT:-1}" = 1 ] && RUBY_FLAGS="--yjit $RUBY_FLAGS"
[ -x "$B/runstat" ] && [ -f "$B/libzmalloc.so" ] || make B="$B" bench >/dev/null
ZM=$PWD/$B/libzmalloc.so
JE=$(ls /usr/lib/libjemalloc.so.[0-9]* 2>/dev/null | head -1 || true)
MI=$(ls /usr/lib/libmimalloc.so.[0-9]* 2>/dev/null | head -1 || true)   # not the -debug/-secure builds
OUT=$PWD/bench/out; mkdir -p $OUT; : > $OUT/ruby.txt
RUNSTAT=$PWD/$B/runstat

configs="libc zmalloc"
[ -n "$JE" ] && configs="$configs jemalloc"
[ -n "$MI" ] && configs="$configs mimalloc"
cfg_env() {
    case $1 in
        libc)     echo "" ;;
        zmalloc)  echo "LD_PRELOAD=$ZM" ;;
        jemalloc) echo "LD_PRELOAD=$JE" ;;
        mimalloc) echo "LD_PRELOAD=$MI" ;;
    esac
}

echo "ruby: $(ruby $RUBY_FLAGS -v)"
echo "allocators: libc, zmalloc${JE:+, jemalloc}${MI:+, mimalloc}"
for b in $BENCHES; do
    for c in $configs; do
        i=1
        while [ $i -le "$REPS" ]; do
            log=$(mktemp); json=$(mktemp -u).json
            if [ "$b" = optcarrot ]; then
                [ -d "$OPTCARROT" ] || { echo "optcarrot not found at $OPTCARROT (set OPTCARROT)"; break; }
                line=$(cd "$OPTCARROT" && RUNSTAT_LOG=$log $RUNSTAT $PIN env $(cfg_env $c) ruby $RUBY_FLAGS bin/optcarrot --benchmark examples/Lan_Master.nes) || line="exit=1"
                extra=$(awk '/^fps:/{printf "metric=%s ", $2}' "$log")
            else
                dir=$YJIT_BENCH/benchmarks/$b
                [ -f "$dir/benchmark.rb" ] || { echo "no yjit-bench benchmark $b in $YJIT_BENCH (set YJIT_BENCH)"; break; }
                line=$(cd "$dir" && RUNSTAT_LOG=$log RESULT_JSON_PATH=$json OUT_CSV_PATH=/tmp/yb.csv $RUNSTAT $PIN env $(cfg_env $c) ruby $RUBY_FLAGS benchmark.rb) || line="exit=1"
                extra=$(ruby -rjson -e 'd = JSON.parse(File.read(ARGV[0])) rescue exit; b = d["bench"].sort; m = b[b.size / 2] * 1000
                    printf("metric=%.2f rss_kb=%d ", m, (d["rss"] || 0) / 1024)' "$json" 2>/dev/null || true)
            fi
            echo "$b $c $line $extra" >> $OUT/ruby.txt
            rm -f "$log" "$json"
            i=$((i + 1))
        done
    done
done

awk '
function med(arr, n,   i, j, t) { for (i = 2; i <= n; i++) { t = arr[i]; j = i - 1; while (j > 0 && arr[j] > t) { arr[j+1] = arr[j]; j-- } arr[j+1] = t } return (n % 2) ? arr[(n+1)/2] : (arr[n/2] + arr[n/2+1]) / 2 }
{
    b = $1; c = $2; m = ""; rss = ""; sy = ""; end = ""; ok = 1
    for (i = 3; i <= NF; i++) { split($i, kv, "="); if (kv[1] == "metric") m = kv[2]; if (kv[1] == "maxrss_kb") rss = kv[2]; if (kv[1] == "rss_kb") end = kv[2]; if (kv[1] == "sys_ms") sy = kv[2]; if (kv[1] == "exit" && kv[2] != 0) ok = 0 }
    if (!ok || m == "") next
    n[b, c]++; M[b, c, n[b, c]] = m + 0; R[b, c, n[b, c]] = rss + 0; S[b, c, n[b, c]] = sy + 0; E[b, c, n[b, c]] = end + 0
    if (!(b in seen_b)) { seen_b[b] = ++nb; order_b[nb] = b }
    if (!(c in seen_c)) { seen_c[c] = ++nc; order_c[nc] = c }
}
END {
    for (bi = 1; bi <= nb; bi++) {
        b = order_b[bi]; unit = (b == "optcarrot") ? "fps" : "iter ms"
        printf "\n%s\n%-10s %10s %8s %12s %8s %11s %8s %8s\n", b, "config", unit, "vs libc", "RSS end MB", "vs libc", "peak RSS MB", "vs libc", "sys ms"
        base = 0; rbase = 0; ebase = 0
        for (ci = 1; ci <= nc; ci++) {
            c = order_c[ci]; k = n[b, c] + 0
            if (!k) { printf "%-10s %10s\n", c, "failed"; continue }
            for (i = 1; i <= k; i++) { m[i] = M[b, c, i]; r[i] = R[b, c, i]; s[i] = S[b, c, i]; e[i] = E[b, c, i] }
            mm = med(m, k); mr = med(r, k); ms = med(s, k); me = med(e, k)
            if (!base) { base = mm; rbase = mr; ebase = me }
            pct = (b == "optcarrot") ? 100 * base / mm : 100 * mm / base
            if (me > 0) printf "%-10s %10.1f %7.0f%% %12.1f %7.0f%% %11.1f %7.0f%% %8.0f\n", c, mm, pct, me / 1024, 100 * me / ebase, mr / 1024, 100 * mr / rbase, ms
            else        printf "%-10s %10.1f %7.0f%% %12s %8s %11.1f %7.0f%% %8.0f\n", c, mm, pct, "-", "", mr / 1024, 100 * mr / rbase, ms
        }
    }
}' $OUT/ruby.txt
echo
echo "RSS end: resident set after a full GC at the end of the run (harness); peak RSS: whole process."
echo "\"vs libc\": relative to musl, lower is better (fps inverted).  raw rows: $OUT/ruby.txt"
