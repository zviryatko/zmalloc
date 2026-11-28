/*
 * Aligned allocation rules:
 *
 *   POSIX posix_memalign  alignment must be a power of two and a multiple of
 *                         sizeof(void *), otherwise EINVAL; result aligned;
 *                         size 0 may return NULL or a unique pointer
 *   C11 aligned_alloc     glibc and musl return NULL + EINVAL for a bad
 *                         alignment and accept a size that is not a multiple
 *                         of the alignment (C17 relaxed that requirement)
 *   memalign (glibc,musl) same as aligned_alloc
 *   everyone              aligned blocks are ordinary blocks: usable size
 *                         >= size, free()able, realloc()able
 */
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include "test.h"

int main(void)
{
    void *p;

    /* invalid alignments */
    CHECK(posix_memalign(&p, 3, 100) == EINVAL, "posix_memalign(3) did not return EINVAL");
    CHECK(posix_memalign(&p, 0, 100) == EINVAL, "posix_memalign(0) did not return EINVAL");
    CHECK(posix_memalign(&p, 24, 100) == EINVAL, "posix_memalign(24) did not return EINVAL");
    CHECK(posix_memalign(&p, sizeof(void *) / 2, 100) == EINVAL, "posix_memalign(< sizeof(void*)) did not return EINVAL");
    void *volatile r;                       /* volatile sink: see conformance.c */
    errno = 0; r = aligned_alloc(48, 96);
    CHECK(r == NULL && errno == EINVAL, "aligned_alloc(48) did not fail with EINVAL");
    /* alignment 0: glibc fails with EINVAL, musl treats it like malloc; either is fine */
    errno = 0; r = aligned_alloc(0, 96);
    CHECK((r == NULL && errno == EINVAL) || (r != NULL && ((uintptr_t)r & 15) == 0), "aligned_alloc(0) neither EINVAL nor a block");
    free(r);

    /* every power-of-two alignment from 8 to 4 MB, several sizes each */
    static const size_t sizes[] = { 0, 1, 15, 16, 17, 100, 1000, 3072, 4096, 5000, 65536, 300000, 3 << 20 };
    for (size_t align = sizeof(void *); align <= (4u << 20); align <<= 1) {
        for (size_t k = 0; k < sizeof sizes / sizeof *sizes; k++) {
            size_t sz = sizes[k];
            p = NULL;
            int rc = posix_memalign(&p, align, sz);
            CHECK(rc == 0, "posix_memalign(%zu, %zu) returned %d", align, sz, rc);
            if (rc) continue;
            CHECK(p != NULL, "posix_memalign(%zu, %zu) gave NULL with rc 0", align, sz);
            if (!p) continue;
            CHECK(((uintptr_t)p & (align - 1)) == 0, "posix_memalign(%zu, %zu) misaligned: %p", align, sz, p);
            CHECK(malloc_usable_size(p) >= sz, "usable < size for posix_memalign(%zu, %zu)", align, sz);
            if (sz) { memset(p, 0x5a, sz); CHECK(((unsigned char *)p)[sz - 1] == 0x5a, "write failed"); }
            /* an aligned block is an ordinary block */
            unsigned char *q = realloc(p, sz + 100);
            CHECK(q != NULL, "realloc of aligned block failed");
            if (q && sz) CHECK(q[sz - 1] == 0x5a, "realloc of aligned block lost content");
            free(q);

            void *a = aligned_alloc(align, sz);
            CHECK(a != NULL, "aligned_alloc(%zu, %zu) failed", align, sz);
            CHECK(a == NULL || ((uintptr_t)a & (align - 1)) == 0, "aligned_alloc(%zu, %zu) misaligned", align, sz);
            free(a);

            void *m = memalign(align, sz);
            CHECK(m != NULL, "memalign(%zu, %zu) failed", align, sz);
            CHECK(m == NULL || ((uintptr_t)m & (align - 1)) == 0, "memalign(%zu, %zu) misaligned", align, sz);
            free(m);
        }
    }

    /* many aligned blocks alive at once do not overlap */
    {
        enum { NB = 512 };
        unsigned char *b[NB];
        for (int i = 0; i < NB; i++) {
            size_t align = (size_t)64 << (i % 7);         /* 64 .. 4096 */
            size_t sz = 1 + (size_t)i * 13;
            b[i] = aligned_alloc(align, sz);
            CHECK(b[i] && ((uintptr_t)b[i] & (align - 1)) == 0, "aligned_alloc(%zu, %zu) misaligned in batch", align, sz);
            if (b[i]) memset(b[i], (unsigned char)i, sz);
        }
        for (int i = 0; i < NB; i++) {
            size_t sz = 1 + (size_t)i * 13;
            CHECK(!b[i] || (b[i][0] == (unsigned char)i && b[i][sz - 1] == (unsigned char)i), "aligned block %d damaged", i);
            free(b[i]);
        }
    }

    T_END("align");
}
