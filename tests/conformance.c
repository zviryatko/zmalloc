/*
 * Rules every malloc is held to, each with the source of the rule:
 *
 *   C11 7.22.3        malloc/calloc/realloc/free contract, alignment suitable
 *                      for any object, calloc zeroing, free(NULL) is a no-op
 *   musl, glibc        malloc(0) returns a unique non-NULL pointer that can
 *                      be freed (both implementations do this)
 *   musl, glibc        failures return NULL and set errno = ENOMEM
 *   x86_64/aarch64 ABI 16-byte alignment of every pointer (musl guarantees it
 *                      for all sizes; glibc's MALLOC_ALIGNMENT is 16)
 *   glibc, musl        malloc_usable_size(p) >= requested size, writing up to
 *                      that many bytes is safe; malloc_usable_size(NULL) == 0
 *   everyone           live blocks never overlap and keep their contents
 */
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include "test.h"

#define N 4000

int main(void)
{
    /* malloc(0): unique, non-NULL, freeable (musl and glibc behaviour) */
    void *z1 = malloc(0), *z2 = malloc(0);
    CHECK(z1 && z2, "malloc(0) returned NULL");
    CHECK(z1 != z2, "malloc(0) pointers not unique");
    free(z1);
    free(z2);
    free(NULL);                                   /* C11: no effect */

    /* alignment and usable size for every size up to a few pages */
    for (size_t sz = 1; sz <= 16384; sz += (sz < 256 ? 1 : 61)) {
        void *p = malloc(sz);
        CHECK(p != NULL, "malloc(%zu) failed", sz);
        if (!p) continue;
        CHECK(((uintptr_t)p & 15) == 0, "malloc(%zu) not 16-byte aligned: %p", sz, p);
        size_t u = malloc_usable_size(p);
        CHECK(u >= sz, "usable %zu < requested %zu", u, sz);
        CHECK(u <= sz + 4096 + sz, "usable %zu absurdly larger than %zu", u, sz);
        memset(p, 0xa5, u);                       /* writing the usable size is safe */
        free(p);
    }
    CHECK(malloc_usable_size(NULL) == 0, "malloc_usable_size(NULL) != 0");

    /* calloc zeroes, including recycled memory */
    for (int round = 0; round < 3; round++) {
        void *blocks[256];
        for (int i = 0; i < 256; i++) {
            size_t sz = (size_t)(i + 1) * 37;
            unsigned char *p = calloc(1, sz);
            CHECK(p != NULL, "calloc(1, %zu) failed", sz);
            if (!p) continue;
            int dirty = 0;
            for (size_t k = 0; k < sz; k++) dirty |= p[k];
            CHECK(!dirty, "calloc(1, %zu) returned non-zero memory", sz);
            memset(p, 0xff, sz);
            blocks[i] = p;
        }
        for (int i = 0; i < 256; i++) free(blocks[i]);
    }
    /* calloc with a large zero-filled block (page tier) */
    {
        size_t sz = 300 * 1024;
        unsigned char *p = calloc(sz, 1);
        CHECK(p != NULL, "calloc(300 KB) failed");
        if (p) { int dirty = 0; for (size_t k = 0; k < sz; k += 4096) dirty |= p[k]; CHECK(!dirty, "large calloc not zero"); free(p); }
    }

    /* overflow and impossible sizes: NULL + ENOMEM, no crash.  The results go
       through volatile sinks: at -O2 GCC deletes an allocation whose result is
       only compared with NULL and assumes it succeeded. */
    {
        volatile size_t half_max = SIZE_MAX / 2, size_max = SIZE_MAX, over_ptrdiff = (size_t)PTRDIFF_MAX + 1;
        void *volatile r;
        errno = 0; r = calloc(half_max, 4);
        CHECK(r == NULL && errno == ENOMEM, "calloc overflow did not fail with ENOMEM (errno %d)", errno);
        errno = 0; r = malloc(size_max);
        CHECK(r == NULL && errno == ENOMEM, "malloc(SIZE_MAX) did not fail with ENOMEM (errno %d)", errno);
        errno = 0; r = malloc(over_ptrdiff);
        CHECK(r == NULL && errno == ENOMEM, "malloc(PTRDIFF_MAX+1) did not fail with ENOMEM");
        errno = 0; r = realloc(NULL, size_max);
        CHECK(r == NULL && errno == ENOMEM, "realloc(NULL, SIZE_MAX) did not fail with ENOMEM");
    }

    /* many live blocks of mixed sizes never overlap and keep their contents */
    {
        static unsigned char *blk[N];
        static size_t len[N];
        uint64_t s = 88172645463325252ull;
        for (int i = 0; i < N; i++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            size_t sz = (s % 100 < 80) ? 1 + s % 512 : (s % 100 < 97) ? 512 + s % 65536 : 65536 + s % (3u << 20);
            blk[i] = malloc(sz);
            len[i] = sz;
            CHECK(blk[i] != NULL, "malloc(%zu) failed at %d", sz, i);
            if (blk[i]) memset(blk[i], (unsigned char)i, sz);
        }
        for (int i = 0; i < N; i++) {
            if (!blk[i]) continue;
            int ok = 1;
            for (size_t k = 0; k < len[i]; k += (len[i] < 64 ? 1 : 61)) ok &= blk[i][k] == (unsigned char)i;
            ok &= blk[i][len[i] - 1] == (unsigned char)i;
            CHECK(ok, "block %d (%zu bytes) was overwritten", i, len[i]);
        }
        for (int i = 0; i < N; i += 2) { free(blk[i]); blk[i] = NULL; }
        for (int i = 0; i < N; i += 2) {              /* refill the holes with other sizes */
            blk[i] = malloc(len[i] / 2 + 1);
            if (blk[i]) memset(blk[i], (unsigned char)~i, len[i] / 2 + 1);
        }
        for (int i = 1; i < N; i += 2) {
            if (!blk[i]) continue;
            CHECK(blk[i][0] == (unsigned char)i && blk[i][len[i] - 1] == (unsigned char)i, "block %d damaged by neighbours", i);
        }
        for (int i = 0; i < N; i++) free(blk[i]);
    }

    T_END("conformance");
}
