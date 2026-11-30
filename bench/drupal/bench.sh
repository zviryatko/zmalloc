#!/bin/sh
# bench.sh ROUNDS N C : Drupal via nginx + php-fpm, allocator configs interleaved per round.
# Prints one row per config/URL: req/s, p50/p99 ms, non-2xx count, minor faults per request, RSS and PSS (KB) summed
# over the fpm workers; "warm" after 100 warm-up requests per URL, "idle" 2 s after the load.
# Needs --cap-add SYS_PTRACE (smaps_rollup of the workers).  CPUs: fpm 2-5, nginx and ab 8-11.
# A config ending in F or H runs /opt/php (the two patches in this directory) instead of Alpine's
# php-fpm84.  F: emalloc goes to malloc (zmalloc's request heap off).  H: zmalloc's request heap,
# dropped at request end, keeping what requests use on average.
ROUNDS=${1:-3}; N=${2:-2000}; C=${3:-4}
export FPM_CHILDREN=${FPM_CHILDREN:-4}
ZM=/usr/lib/libzmalloc.so
JE=$(ls /usr/lib/libjemalloc.so.[0-9]* | head -1)
MI=$(ls /usr/lib/libmimalloc.so.[0-9]* | head -1)
URLS=${URLS:-$(cat /bench/urls 2>/dev/null || echo "/ /node/7 /taxonomy/term/3")}
# libc/zmalloc/jemalloc/mimalloc without T or F leak every object alive at request end (see README)
CONFIGS=${CONFIGS:-"zendmm zendmmF zmallocF zmalloc4F zmallocH zmallocH16 jemallocF zmallocT"}
# zmallocH[CAP][N][L]: request heap; CAP = ZMALLOC_HEAP_KEEP_KB in MB (no cap if absent);
# N = no purging during a request (ZMALLOC_RETAIN_KB=1 GB); L = purge with MADV_FREE
cfg_env() { case $1 in
  *F) echo "USE_ZMALLOC_HEAP=0 $(cfg_env ${1%F})";;
  zmallocH*) k=${1#zmallocH}; e="USE_ZEND_ALLOC=0 LD_PRELOAD=$ZM"
              case $k in *L) e="$e ZMALLOC_MADV=free"; k=${k%L};; esac
              case $k in *N) e="$e ZMALLOC_RETAIN_KB=1048576"; k=${k%N};; esac
              [ -n "$k" ] && e="$e ZMALLOC_HEAP_KEEP_KB=$((k * 1024))"; echo "$e";;
  zendmm) echo "X=1";; zendmm+zmalloc) echo "LD_PRELOAD=$ZM";;
  libc) echo "USE_ZEND_ALLOC=0";; zmalloc) echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$ZM";;
  jemalloc) echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$JE";; mimalloc) echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$MI";;
  # T = tracked alloc: PHP frees objects still alive at request end (needs report_memleaks=0)
  libcT) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1";; zmallocT) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 LD_PRELOAD=$ZM";;
  zmalloc4) echo "USE_ZEND_ALLOC=0 LD_PRELOAD=$ZM ZMALLOC_RETAIN_KB=4096";;
  zmallocT4) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 LD_PRELOAD=$ZM ZMALLOC_RETAIN_KB=4096";;
  jemallocT) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 LD_PRELOAD=$JE";; mimallocT) echo "USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 LD_PRELOAD=$MI";; esac; }
# SERVER=nginx (default) or apache: event MPM + Drupal's .htaccess, PHP via mod_proxy_fcgi
case ${SERVER:-nginx} in
  apache) taskset -c 8-11 httpd -f /etc/apache2/bench.conf;;
  *)      taskset -c 8-11 nginx;;
esac
workers_flt() {  # sum of minor page faults of fpm workers
  m=$(cat /tmp/php-fpm.pid); f=0
  for c in $(cat /proc/$m/task/$m/children); do f=$((f + $(awk '{print $10}' /proc/$c/stat))); done; echo $f; }
workers_mem() {  # sum RSS and PSS (KB) of fpm workers
  m=$(cat /tmp/php-fpm.pid); r=0; p=0
  for c in $(cat /proc/$m/task/$m/children); do
    r=$((r + $(awk '/^Rss:/{print $2}' /proc/$c/smaps_rollup))); p=$((p + $(awk '/^Pss:/{print $2}' /proc/$c/smaps_rollup)))
  done; echo "$r $p"; }
for round in $(seq $ROUNDS); do
 for cfg in $CONFIGS; do
  case $cfg in *F|zmallocH*) fpm=/opt/php/sbin/php-fpm;; *) fpm=php-fpm84;; esac
  env $(cfg_env $cfg) taskset -c 2-5 $fpm -d report_memleaks=0 -y /etc/php84/php-fpm.conf
  until [ -n "$(cat /proc/$(cat /tmp/php-fpm.pid 2>/dev/null)/task/*/children 2>/dev/null)" ]; do sleep 0.2; done
  for u in $URLS; do ab -q -n 100 -c $C "http://127.0.0.1:8080$u" >/dev/null 2>&1; done   # warm opcache + render cache
  set -- $(workers_mem); echo "$round $cfg warm rss_kb=$1 pss_kb=$2"
  for u in $URLS; do
    f0=$(workers_flt)
    out=$(taskset -c 8-11 ab -q -n $N -c $C "http://127.0.0.1:8080$u" 2>&1)
    flt=$(( ($(workers_flt) - f0) / N ))
    rps=$(echo "$out" | awk '/Requests per second/{print $4}')
    p50=$(echo "$out" | awk '/^ *50%/{print $2}'); p99=$(echo "$out" | awk '/^ *99%/{print $2}')
    bad=$(echo "$out" | awk '/Non-2xx|Failed requests/{s+=$NF} END{print s+0}')
    set -- $(workers_mem)
    echo "$round $cfg $u rps=$rps p50=$p50 p99=$p99 bad=$bad flt=$flt rss_kb=$1 pss_kb=$2"
  done
  sleep 2; set -- $(workers_mem); echo "$round $cfg idle rss_kb=$1 pss_kb=$2"
  kill $(cat /tmp/php-fpm.pid); sleep 1
 done
done
