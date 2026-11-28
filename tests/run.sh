#!/bin/sh
# run.sh LIB test-binary...   runs every test with LD_PRELOAD=LIB
# run.sh -   test-binary...   runs tests that have zmalloc linked in
set -u
lib=$1; shift
fail=0
for t in "$@"; do
    name=$(basename "$t")
    if [ "$lib" = - ]; then
        printf '%-26s (linked)   ' "$name"
        ZMALLOC_TEST_ON=1 "$t" 2>&1 | sed 's/^/    /' | tail -n 12 > /tmp/zmalloc-test.out; rc=$?
    else
        printf '%-26s %-28s' "$name" "$(basename "$lib")"
        ZMALLOC_TEST_ON=1 LD_PRELOAD=$lib "$t" 2>&1 | sed 's/^/    /' | tail -n 12 > /tmp/zmalloc-test.out; rc=$?
    fi
    # the pipeline's status is sed/tail's: take the test's own verdict from its last line
    if grep -q ' 0 failed$' /tmp/zmalloc-test.out && ! grep -q 'FAIL' /tmp/zmalloc-test.out; then
        echo "ok   $(grep -E '[0-9]+ checks' /tmp/zmalloc-test.out | tail -1 | sed 's/^ *//')"
    else
        echo "FAIL"; cat /tmp/zmalloc-test.out; fail=1
    fi
done
rm -f /tmp/zmalloc-test.out
exit $fail
