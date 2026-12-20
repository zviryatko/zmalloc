#!/bin/sh
# tests/php/run.sh [REPS]
#
# Runs the PHP scripts in tests/php/cases under every allocator available in
# this image and checks that each one succeeds and computes the same digest as
# stock PHP.  Prints wall time and peak RSS (median of REPS runs, default 1).
#
#   zendmm         stock PHP: Zend Memory Manager (libc malloc for the rest)
#   libc           USE_ZEND_ALLOC=0: everything through libc malloc (musl mallocng or glibc ptmalloc)
#   zmalloc        USE_ZEND_ALLOC=0 + LD_PRELOAD=libzmalloc.so
#   zmalloc-debug  same with the debug build (poisoning, full free-list checks)
#   jemalloc       USE_ZEND_ALLOC=0 + jemalloc   (if installed)
#   mimalloc       USE_ZEND_ALLOC=0 + mimalloc   (if installed)
#
# Env: PHP=php  B=build  SCALE=1 (work per script)  CASES="objects arrays json cli"  CONFIGS=...
set -eu
cd "$(dirname "$0")/../.."
REPS=${1:-1}
B=${B:-build}
PHP=${PHP:-php}
SCALE=${SCALE:-1}
CASES=${CASES:-"objects arrays json cli"}
make -s B="$B" "$B/libzmalloc.so" "$B/libzmalloc-debug.so" "$B/runstat" >/dev/null
ZM=$PWD/$B/libzmalloc.so
ZD=$PWD/$B/libzmalloc-debug.so
find_lib() {   # first file matching $1 in the library directories, not a debug/secure build
    for d in /usr/lib /usr/local/lib /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu; do
        for f in $d/$1; do case $f in *debug*|*secure*|*insecure*) continue;; esac; [ -f "$f" ] && { echo "$f"; return; }; done
    done; return 0; }
JE=$(find_lib 'libjemalloc.so.[0-9]*')
MI=$(find_lib 'libmimalloc.so.[0-9]*')
if ldd "$(command -v "$PHP")" 2>/dev/null | grep -q musl; then LIBC=musl; else LIBC=glibc; fi
CONFIGS=${CONFIGS:-"zendmm libc zmalloc zmalloc-debug${JE:+ jemalloc}${MI:+ mimalloc}"}
cfg_env() {
    case $1 in
        zendmm)        echo "X=1" ;;
        libc)          echo "USE_ZEND_ALLOC=0" ;;
        zmalloc)       echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$ZM" ;;
        zmalloc-debug) echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$ZD" ;;
        jemalloc)      echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$JE" ;;
        mimalloc)      echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$MI" ;;
    esac
}
med() { tr ' ' '\n' | grep . | sort -n | awk '{a[NR]=$1} END {print (NR % 2) ? a[(NR+1)/2] : (a[NR/2] + a[NR/2+1]) / 2}'; }
kv() { echo "$2" | tr ' ' '\n' | sed -n "s/^$1=//p" | head -1; }

echo "php:  $($PHP -v | head -1)"
echo "libc: $LIBC; jemalloc: ${JE:-none}; mimalloc: ${MI:-none}; scale $SCALE, $REPS run(s) each"
printf '\n%-8s %-14s %-6s %9s %9s %8s  %s\n' case config result "wall ms" "vs zend" "RSS MB" digest
fail=0
log=$(mktemp)
for c in $CASES; do
    base_digest=; base_wall=
    for cfg in $CONFIGS; do
        walls=; rsss=; res=ok; digest=-
        i=1
        while [ $i -le "$REPS" ]; do
            : > "$log"
            line=$(RUNSTAT_LOG=$log $B/runstat env $(cfg_env $cfg) $PHP -d memory_limit=-1 tests/php/cases/$c.php $SCALE || true)
            ok=$(grep "^$c ok " "$log" || true)
            if [ "$(kv exit "$line")" != 0 ] || [ -z "$ok" ]; then
                res=FAIL; echo "--- $c under $cfg: $line"; tail -n 15 "$log" | sed 's/^/    /'
                break
            fi
            d=$(kv digest "$(echo "$ok" | cut -d' ' -f3-)")
            [ "$digest" = - ] || [ "$digest" = "$d" ] || res=FLAKY
            digest=$d
            walls="$walls $(kv wall_ms "$line")"; rsss="$rsss $(kv maxrss_kb "$line")"
            i=$((i + 1))
        done
        if [ $res = ok ]; then
            [ -n "$base_digest" ] || base_digest=$digest
            [ "$digest" = "$base_digest" ] || res=DIFF
        fi
        [ $res = ok ] || fail=1
        if [ -n "$walls" ]; then
            w=$(echo "$walls" | med); r=$(echo "$rsss" | med)
            [ -n "$base_wall" ] || base_wall=$w
            printf '%-8s %-14s %-6s %9.0f %8.0f%% %8.1f  %s\n' "$c" "$cfg" $res "$w" "$(echo "$w $base_wall" | awk '{print 100*$1/$2}')" "$(echo "$r" | awk '{print $1/1024}')" "$digest"
        else
            printf '%-8s %-14s %-6s\n' "$c" "$cfg" $res
        fi
    done
done
rm -f "$log"
echo
[ $fail = 0 ] && echo "all configurations passed and agree" || echo "FAILURES above"
exit $fail
