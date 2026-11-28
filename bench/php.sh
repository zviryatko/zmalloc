#!/bin/sh
# bench/php.sh [REPS]
#
# PHP CLI scripts under several allocators, medians of REPS runs (default 3):
#
#   zendmm           stock: Zend Memory Manager for PHP, libc malloc for the rest
#   zendmm+zmalloc   stock ZendMM, zmalloc preloaded for extensions/libc traffic
#   libc             USE_ZEND_ALLOC=0: everything through libc malloc (musl mallocng on Alpine)
#   zmalloc          USE_ZEND_ALLOC=0 + zmalloc
#   jemalloc         USE_ZEND_ALLOC=0 + jemalloc      (if /usr/lib/libjemalloc.so.* exists)
#   mimalloc         USE_ZEND_ALLOC=0 + mimalloc      (if /usr/lib/libmimalloc.so.* exists)
#
# Needs: php in PATH, curl (for Zend/bench.php), `make bench` (done here if missing).
# Env: PHP=php84  CPU=2 (core to pin to)  SCRIPTS="zend_bench strings json objects composite"
set -eu
cd "$(dirname "$0")/.."
REPS=${1:-3}
B=${B:-build}
PHP=${PHP:-php}
CPU=${CPU:-}
PIN=${CPU:+taskset -c $CPU}
[ -x "$B/runstat" ] && [ -f "$B/libzmalloc.so" ] || make B="$B" bench >/dev/null
ZM=$PWD/$B/libzmalloc.so
JE=$(ls /usr/lib/libjemalloc.so.[0-9]* 2>/dev/null | head -1 || true)
MI=$(ls /usr/lib/libmimalloc.so.[0-9]* 2>/dev/null | head -1 || true)   # not the -debug/-secure builds
[ -f bench/php/zend_bench.php ] || curl -fsSL -o bench/php/zend_bench.php https://raw.githubusercontent.com/php/php-src/master/Zend/bench.php
SCRIPTS=${SCRIPTS:-"zend_bench strings json objects composite"}
OUT=bench/out; mkdir -p $OUT; : > $OUT/php.txt

configs="zendmm zendmm+zmalloc libc zmalloc"
[ -n "$JE" ] && configs="$configs jemalloc"
[ -n "$MI" ] && configs="$configs mimalloc"
cfg_env() {
    case $1 in
        zendmm)          echo "" ;;
        zendmm+zmalloc)  echo "LD_PRELOAD=$ZM" ;;
        libc)            echo "USE_ZEND_ALLOC=0" ;;
        zmalloc)         echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$ZM" ;;
        jemalloc)        echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$JE" ;;
        mimalloc)        echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$MI" ;;
    esac
}

echo "php: $($PHP -v | head -1)"
echo "allocators: musl/libc, zmalloc${JE:+, jemalloc ($JE)}${MI:+, mimalloc ($MI)}"
for s in $SCRIPTS; do
    for c in $configs; do
        i=1
        while [ $i -le "$REPS" ]; do
            line=$($B/runstat $PIN env $(cfg_env $c) $PHP -d memory_limit=-1 -d opcache.enable_cli=0 bench/php/$s.php 2>/dev/null) || line="exit=1"
            echo "$s $c $line" >> $OUT/php.txt
            i=$((i + 1))
        done
    done
done

# medians per script/config, percentage against zendmm
awk '
function med(arr, n,   i, j, t) { for (i = 2; i <= n; i++) { t = arr[i]; j = i - 1; while (j > 0 && arr[j] > t) { arr[j+1] = arr[j]; j-- } arr[j+1] = t } return (n % 2) ? arr[(n+1)/2] : (arr[n/2] + arr[n/2+1]) / 2 }
{
    s = $1; c = $2; wall = ""; rss = ""; after = ""
    for (i = 3; i <= NF; i++) { split($i, kv, "="); if (kv[1] == "wall_ms") wall = kv[2]; if (kv[1] == "maxrss_kb") rss = kv[2]; if (kv[1] == "rss_after_free_kb" || kv[1] == "rss_end_kb") after = kv[2]; if (kv[1] == "exit" && kv[2] != 0) wall = "" }
    if (wall == "") { fails[s, c]++; next }
    n[s, c]++; W[s, c, n[s, c]] = wall + 0; R[s, c, n[s, c]] = rss + 0; A[s, c, n[s, c]] = after + 0
    if (!(s in seen_s)) { seen_s[s] = ++ns; order_s[ns] = s }
    if (!(c in seen_c)) { seen_c[c] = ++nc; order_c[nc] = c }
}
END {
    for (si = 1; si <= ns; si++) {
        s = order_s[si]
        printf "\n%s\n%-18s %10s %8s %12s %8s %14s %8s\n", s, "config", "wall ms", "vs base", "peak RSS MB", "vs base", "after frees MB", "vs base"
        base = 0; rbase = 0; abase = 0
        for (ci = 1; ci <= nc; ci++) {
            c = order_c[ci]; k = n[s, c] + 0
            if (!k) { printf "%-18s %10s\n", c, "failed"; continue }
            for (i = 1; i <= k; i++) { w[i] = W[s, c, i]; r[i] = R[s, c, i]; a[i] = A[s, c, i] }
            mw = med(w, k); mr = med(r, k); ma = med(a, k)
            if (!base) { base = mw; rbase = mr; abase = ma }
            if (ma > 0) printf "%-18s %10.0f %7.0f%% %12.1f %7.0f%% %14.1f %7.0f%%\n", c, mw, 100 * mw / base, mr / 1024, 100 * mr / rbase, ma / 1024, 100 * ma / abase
            else        printf "%-18s %10.0f %7.0f%% %12.1f %7.0f%% %14s\n", c, mw, 100 * mw / base, mr / 1024, 100 * mr / rbase, "-"
        }
    }
}' $OUT/php.txt
echo
echo "peak RSS: whole process; after frees: RSS the script reports after dropping its data (zend_bench has none)."
echo "vs base: relative to stock PHP (ZendMM + libc), lower is better.  raw rows: $OUT/php.txt"
