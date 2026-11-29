#!/bin/sh
# bench.sh ROUNDS N C : Drupal via nginx + php-fpm, allocator configs interleaved per round.
# Prints one row per config/URL: req/s, p50/p99 ms, non-2xx count, RSS and PSS (KB) summed
# over the fpm workers; "warm" after 100 warm-up requests per URL, "idle" 2 s after the load.
# Needs --cap-add SYS_PTRACE (smaps_rollup of the workers).  CPUs: fpm 2-5, nginx and ab 8-11.
ROUNDS=${1:-3}; N=${2:-2000}; C=${3:-4}
export FPM_CHILDREN=${FPM_CHILDREN:-4}
ZM=/usr/lib/libzmalloc.so
JE=$(ls /usr/lib/libjemalloc.so.[0-9]* | head -1)
MI=$(ls /usr/lib/libmimalloc.so.[0-9]* | head -1)
URLS=${URLS:-"/ /node/7 /taxonomy/term/3"}
# libc/zmalloc/jemalloc/mimalloc without T leak every object alive at request end (see README)
CONFIGS=${CONFIGS:-"zendmm zendmm+zmalloc libcT zmallocT zmallocT4 jemallocT mimallocT"}
cfg_env() { case $1 in
  zendmm) echo "X=1";; zendmm+zmalloc) echo "LD_PRELOAD=$ZM";;
  libc) echo "USE_ZEND_ALLOC=0";; zmalloc) echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$ZM";;
  jemalloc) echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$JE";; mimalloc) echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$MI";;
  # T = tracked alloc: PHP frees objects still alive at request end (needs report_memleaks=0)
  libcT) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1";; zmallocT) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 LD_PRELOAD=$ZM";;
  zmallocT4) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 LD_PRELOAD=$ZM ZMALLOC_RETAIN_KB=4096";;
  jemallocT) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 LD_PRELOAD=$JE";; mimallocT) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 LD_PRELOAD=$MI";; esac; }
taskset -c 8-11 nginx
workers_mem() {  # sum RSS and PSS (KB) of fpm workers
  m=$(cat /tmp/php-fpm.pid); r=0; p=0
  for c in $(cat /proc/$m/task/$m/children); do
    r=$((r + $(awk '/^Rss:/{print $2}' /proc/$c/smaps_rollup))); p=$((p + $(awk '/^Pss:/{print $2}' /proc/$c/smaps_rollup)))
  done; echo "$r $p"; }
for round in $(seq $ROUNDS); do
 for cfg in $CONFIGS; do
  env $(cfg_env $cfg) taskset -c 2-5 php-fpm84 -d report_memleaks=0 -y /etc/php84/php-fpm.conf
  until [ -n "$(cat /proc/$(cat /tmp/php-fpm.pid 2>/dev/null)/task/*/children 2>/dev/null)" ]; do sleep 0.2; done
  for u in $URLS; do ab -q -n 100 -c $C "http://127.0.0.1:8080$u" >/dev/null 2>&1; done   # warm opcache + render cache
  set -- $(workers_mem); echo "$round $cfg warm rss_kb=$1 pss_kb=$2"
  for u in $URLS; do
    out=$(taskset -c 8-11 ab -q -n $N -c $C "http://127.0.0.1:8080$u" 2>&1)
    rps=$(echo "$out" | awk '/Requests per second/{print $4}')
    p50=$(echo "$out" | awk '/^ *50%/{print $2}'); p99=$(echo "$out" | awk '/^ *99%/{print $2}')
    bad=$(echo "$out" | awk '/Non-2xx|Failed requests/{s+=$NF} END{print s+0}')
    set -- $(workers_mem)
    echo "$round $cfg $u rps=$rps p50=$p50 p99=$p99 bad=$bad rss_kb=$1 pss_kb=$2"
  done
  sleep 2; set -- $(workers_mem); echo "$round $cfg idle rss_kb=$1 pss_kb=$2"
  kill $(cat /tmp/php-fpm.pid); sleep 1
 done
done
