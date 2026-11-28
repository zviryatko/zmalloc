/*
 * realloc contract (C11 7.22.3.5, as implemented by musl and glibc):
 *
 *   realloc(NULL, n)  behaves like malloc(n)
 *   realloc(p, n)     keeps min(old, new) bytes of content, whether the block
 *                     moves or not, across every size tier
 *   realloc(p, 0)     is implementation-defined; musl returns a fresh minimal
 *                     block, glibc frees and returns NULL. Both are accepted,
 *                     a non-NULL result must be freeable.
 *   a failed realloc  leaves the original block untouched
 */
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include "test.h"

static void fill(unsigned char *p, size_t from, size_t to)
{
    for (size_t i = from; i < to; i++) p[i] = (unsigned char)(i * 7 + 3);
}

static int verify(const unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != (unsigned char)(i * 7 + 3)) return 0;
    return 1;
}

int main(void)
{
    /* realloc(NULL, n) == malloc(n) */
    unsigned char *p = realloc(NULL, 100);
    CHECK(p != NULL, "realloc(NULL, 100) failed");
    CHECK(malloc_usable_size(p) >= 100, "usable < 100");
    fill(p, 0, 100);

    /* grow through every tier: 16-byte bins, multi-page runs, 2 MB mappings */
    static const size_t steps[] = {
        100, 16, 64, 500, 3000, 3072, 3073, 5000, 40000, 200000, 2000000, 2076672, 2076673,
        3 << 20, 5 << 20, 9 << 20, 33 << 20, 9 << 20, 5 << 20, (5 << 20) - 1, 2100000, 1000000, 100000, 4000, 3000, 100, 1
    };
    size_t cur = 100;
    for (size_t k = 0; k < sizeof steps / sizeof *steps; k++) {
        size_t n = steps[k];
        unsigned char *q = realloc(p, n);
        CHECK(q != NULL, "realloc to %zu failed", n);
        if (!q) break;
        size_t keep = cur < n ? cur : n;
        CHECK(verify(q, keep), "realloc %zu -> %zu lost content", cur, n);
        CHECK(malloc_usable_size(q) >= n, "usable %zu < %zu after realloc", malloc_usable_size(q), n);
        CHECK(((uintptr_t)q & 15) == 0, "realloc result not 16-byte aligned");
        if (n > cur) fill(q, cur, n);
        p = q;
        cur = n;
    }
    free(p);

    /* interleaved growth of many buffers (fragmentation, in-place growth, moves) */
    {
        enum { NB = 64 };
        unsigned char *b[NB];
        size_t len[NB];
        for (int i = 0; i < NB; i++) { len[i] = 1 + (size_t)i * 3; b[i] = malloc(len[i]); fill(b[i], 0, len[i]); }
        for (int round = 0; round < 14; round++) {
            for (int i = 0; i < NB; i++) {
                size_t n = len[i] * 2 + (size_t)i;
                unsigned char *q = realloc(b[i], n);
                CHECK(q != NULL, "realloc %zu failed", n);
                if (!q) continue;
                CHECK(verify(q, len[i]), "buffer %d lost content growing %zu -> %zu", i, len[i], n);
                fill(q, len[i], n);
                b[i] = q;
                len[i] = n;
            }
        }
        for (int i = 0; i < NB; i++) {              /* shrink back */
            unsigned char *q = realloc(b[i], len[i] / 8 + 1);
            CHECK(q && verify(q, len[i] / 8 + 1), "shrink of buffer %d lost content", i);
            free(q);
        }
    }

    /* realloc(p, 0): no crash, result freeable if non-NULL */
    {
        void *r = malloc(64);
        void *z = realloc(r, 0);
        CHECK(1, "realloc(p, 0) returned %s", z ? "a block (musl style)" : "NULL (glibc style)");
        free(z);
    }

    /* a failing realloc keeps the block */
    {
        unsigned char *r = malloc(1000);
        fill(r, 0, 1000);
        volatile size_t too_big = SIZE_MAX;       /* volatile: keep the compiler from diagnosing the call */
        errno = 0;
        void *f = realloc(r, too_big);
        CHECK(f == NULL && errno == ENOMEM, "realloc(p, SIZE_MAX) did not fail with ENOMEM");
        if (f == NULL) {
            CHECK(verify(r, 1000), "block damaged by failed realloc");
            free(r);
        } else {
            free(f);
        }
    }

    T_END("realloc");
}
