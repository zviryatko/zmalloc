#!/bin/sh
# tests/drupal/run.sh [N] [C]
#
# Drupal 11 Umami demo (see install.sh) on php-fpm + nginx under each
# allocator.  For every configuration:
#
#   1. correctness: logs in as admin, fetches public and admin pages, checks
#      the status codes and that each page (random tokens masked) is the same
#      as under stock PHP; any worker crash or zmalloc message in the fpm log
#      is a failure;
#   2. load: N requests per public URL and N/5 on an admin page, C at a time
#      (ab); reports req/s summed over the URLs as a harmonic mean, failed
#      requests, and the RSS of the fpm workers afterwards.
#
# Configurations (all but zendmm run USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 and
# report_memleaks=0, see README "PHP-FPM"):
#   zendmm  libc (musl or glibc)  zmalloc  zmalloc-debug  jemalloc  mimalloc
#
# Env: FPM_CHILDREN=4  CONFIGS=...  Needs nginx, ab, curl.
set -u
N=${1:-500}
C=${2:-4}
export FPM_CHILDREN=${FPM_CHILDREN:-4}
cd "$(dirname "$0")/../.."
HERE=$PWD/tests/drupal
ZM=$PWD/build/libzmalloc.so
ZD=$PWD/build/libzmalloc-debug.so
find_lib() {
    for d in /usr/lib /usr/local/lib /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu; do
        for f in $d/$1; do case $f in *debug*|*secure*) continue;; esac; [ -f "$f" ] && { echo "$f"; return 0; }; done
    done; return 0; }
JE=$(find_lib 'libjemalloc.so.[0-9]*')
MI=$(find_lib 'libmimalloc.so.[0-9]*')
if ldd "$(command -v php-fpm)" 2>/dev/null | grep -q musl; then LIBC=musl; else LIBC=glibc; fi
CONFIGS=${CONFIGS:-"zendmm libc zmalloc zmalloc-debug${JE:+ jemalloc}${MI:+ mimalloc}"}
T="USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1"
cfg_env() {
    case $1 in
        zendmm)        echo "X=1" ;;
        libc)          echo "$T" ;;
        zmalloc)       echo "$T LD_PRELOAD=$ZM" ;;
        zmalloc-debug) echo "$T LD_PRELOAD=$ZD" ;;
        jemalloc)      echo "$T LD_PRELOAD=$JE" ;;
        mimalloc)      echo "$T LD_PRELOAD=$MI" ;;
    esac
}
BASE=http://127.0.0.1:8080
# url expected-status
PAGES="/ 200
/en/recipes 200
/en/articles 200
/es/recipes 200
/en/recipes/deep-mediterranean-quiche 200
/en/articles/give-your-oatmeal-the-ultimate-makeover 200
/es/node/1 200
/user/login 200
/en/no-such-page 404"
ADMIN="/en/admin/content 200
/en/node/add/recipe 200
/en/node/1/edit 200
/en/admin/structure/types 200
/en/admin/reports/status 200"
LOAD="/ /en/recipes /en/recipes/deep-mediterranean-quiche /en/articles/give-your-oatmeal-the-ultimate-makeover /es/recipes /user/login"
W=$(mktemp -d)

# masks what differs between two renders of the same page
masked() {
    sed -E -e 's/></>\n</g' -e 's/data-drupal-selector="[^"]*"/data-drupal-selector="X"/g' \
           -e 's/(form-|js-view-dom-id-)[A-Za-z0-9_-]+/\1X/g' \
           -e 's/[A-Za-z0-9_-]{32,}/T/g' -e 's/(token|itok|_wrapper_format)=[^"&]*/\1=T/g' \
           -e 's/[0-9]{10}/N/g' -e 's/[0-9]{2}:[0-9]{2}:[0-9]{2}/HH:MM:SS/g' \
           -e 's/([0-9]+ (sec|min|hour|day|week|month|year)[a-z]* ?)+ago/AGE ago/g' \
           -e 's/[0-9]+ (sec|min|hour|day)[a-z]*/N \1/g' "$1"
}
fpm_children() { m=$(cat /tmp/php-fpm.pid 2>/dev/null) && cat /proc/$m/task/*/children 2>/dev/null; }
workers_rss() { r=0; for c in $(fpm_children); do r=$((r + $(awk '/^VmRSS:/{print $2}' /proc/$c/status))); done; echo $r; }
login() {   # cookie for admin in $W/cookie
    rm -f $W/jar
    fb=$(curl -s -c $W/jar "$BASE/user/login" | sed -n 's/.*name="form_build_id" value="\([^"]*\)".*/\1/p' | head -1)
    curl -s -b $W/jar -c $W/jar -o /dev/null -d "name=admin&pass=admin&form_build_id=$fb&form_id=user_login_form&op=Log+in" "$BASE/user/login"
    awk '$6 ~ /^S?SESS/ {print $6 "=" $7}' $W/jar > $W/cookie
}

nginx -c $HERE/nginx.conf
echo "php:  $(php -v | head -1)"
echo "libc: $LIBC; jemalloc: ${JE:-none}; mimalloc: ${MI:-none}; $FPM_CHILDREN fpm workers; load: $N requests per URL, $C concurrent"
printf '\n%-14s %-6s %10s %9s %8s %12s\n' config pages "req/s" "vs zend" failed "worker RSS MB"
fail=0
for cfg in $CONFIGS; do
    : > /tmp/php-fpm.log
    # report_memleaks=0 lets the tracked allocator free what is left at request
    # end; PHP 8.6 deprecates the directive, so hide the startup notice
    env $(cfg_env $cfg) php-fpm -d report_memleaks=0 -d display_startup_errors=0 -y $HERE/fpm.conf 2>/dev/null
    i=0; until [ -n "$(fpm_children)" ] || [ $i -ge 50 ]; do sleep 0.2; i=$((i + 1)); done
    res=ok
    # 1. correctness
    login
    [ -s $W/cookie ] || { res=FAIL; echo "  $cfg: admin login failed"; }
    ck=$(cat $W/cookie 2>/dev/null)
    for pass in warm check; do   # the first render of a page differs (BigPipe placeholders, cold render cache)
        echo "$PAGES
$ADMIN" | while read -r u want; do
            # big_pipe_nojs: render placeholders inline, so a page does not
            # depend on what the render cache held when it was requested
            case "$ADMIN" in *"$u $want"*) hdr="Cookie: $ck; big_pipe_nojs=1";; *) hdr="Cookie: big_pipe_nojs=1";; esac
            code=$(curl -s -H "$hdr" -o $W/body -w '%{http_code}' "$BASE$u")
            f=$W/$cfg$(echo "$u" | tr '/' '_').txt
            masked $W/body > $f
            echo "$u $code $(md5sum < $f | cut -c1-12)"
        done > $W/pages.$cfg
    done
    while read -r u code sum size; do
        want=$(echo "$PAGES
$ADMIN" | awk -v u="$u" '$1 == u {print $2}')
        [ "$code" = "$want" ] || { res=FAIL; echo "  $cfg: $u returned $code, want $want"; }
    done < $W/pages.$cfg
    if [ "$cfg" != zendmm ] && [ -f $W/pages.zendmm ]; then
        if ! cmp -s $W/pages.zendmm $W/pages.$cfg; then
            res=DIFF
            for u in $(diff -u $W/pages.zendmm $W/pages.$cfg | awk '/^[+]\//{print substr($1, 2)}'); do
                f=$(echo "$u" | tr '/' '_').txt
                echo "  $u differs from zendmm:"
                diff -u $W/zendmm$f $W/$cfg$f | grep '^[-+][^-+]' | head -6 | cut -c1-200 | sed 's/^/    /'
            done
        fi
    fi
    # 2. load
    sum_inv=0; nurl=0; failed=0
    for u in $LOAD "/en/admin/content"; do
        n=$N; extra=
        [ "$u" = /en/admin/content ] && { n=$((N / 5)); extra="-C $ck"; }
        out=$(ab -q -n $n -c $C $extra "$BASE$u" 2>&1)
        rps=$(echo "$out" | awk '/Requests per second/{print $4}')
        # failed = non-2xx answers and broken connections; ab's "Length" failures
        # are only pages whose size varies (tokens), not errors
        bad=$(echo "$out" | awk '/Non-2xx/{s+=$NF} /\(Connect:/{gsub(/[(),]/, " "); s+=$2+$4+$8} END{print s+0}')
        failed=$((failed + bad))
        [ -n "$rps" ] && { sum_inv=$(echo "$sum_inv $rps" | awk '{print $1 + 1/$2}'); nurl=$((nurl + 1)); }
    done
    rps=$(echo "$sum_inv $nurl" | awk '{print ($1 > 0) ? $2/$1 : 0}')
    rss=$(workers_rss)
    [ "$failed" = 0 ] || res=FAIL
    if grep -Eq 'exited on signal|SIGSEGV|SIGABRT|zmalloc:|munmap_chunk|double free|corrupted' /tmp/php-fpm.log; then
        res=FAIL; grep -E 'signal|zmalloc:|munmap|double|corrupt' /tmp/php-fpm.log | head -5 | sed 's/^/  /'
    fi
    [ "$cfg" = zendmm ] && base=$rps
    printf '%-14s %-6s %10.1f %8.0f%% %8d %12.1f\n' $cfg $res "$rps" "$(echo "$rps ${base:-$rps}" | awk '{print 100*$1/$2}')" "$failed" "$(echo $rss | awk '{print $1/1024}')"
    [ $res = ok ] || fail=1
    kill $(cat /tmp/php-fpm.pid); sleep 1
done
nginx -c $HERE/nginx.conf -s stop
echo
echo "pages: status codes and page contents compared with zendmm (random tokens masked)"
rm -rf $W
[ $fail = 0 ] && echo "all configurations passed" || echo "FAILURES above"
exit $fail
