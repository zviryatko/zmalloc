/*
 * Randomised correctness test: a table of live blocks filled with a per-block
 * byte pattern; random malloc / calloc / realloc / aligned_alloc / free with
 * the contents, alignment, zeroing and malloc_usable_size verified at every
 * step.  Sizes cover all three tiers (16-byte bins, page runs, 2 MB maps).
 *
 *   stress [ops] [seed]      default 400,000 ops (STRESS_OPS env overrides)
 */
#include <malloc.h>
#include <stdint.h>
#include "test.h"

#define SLOTS 4096
struct blk { unsigned char *p; size_t sz; unsigned char pat; };

static uint64_t rnd(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }

static size_t rsize(uint64_t *s)
{
    uint64_t r = rnd(s) % 1000;
    if (r < 700) return 1 + rnd(s) % 1024;
    if (r < 900) return 1025 + rnd(s) % (65536 - 1024);
    if (r < 985) return 65537 + rnd(s) % (3u << 20);
    return (3u << 20) + rnd(s) % (6u << 20);
}

/* full check up to a page, sampled beyond that (blocks go up to 9 MB) */
static int check_bytes(const unsigned char *p, size_t n, unsigned char pat)
{
    if (n <= 4096) {
        for (size_t i = 0; i < n; i++) if (p[i] != pat) return 0;
        return 1;
    }
    for (size_t i = 0; i < 256; i++) if (p[i] != pat || p[n - 1 - i] != pat) return 0;
    for (size_t i = 256; i < n - 256; i += 509) if (p[i] != pat) return 0;
    return 1;
}

static int check(const struct blk *b)
{
    return check_bytes(b->p, b->sz, b->pat);
}

static int alloc_into(struct blk *b, uint64_t *s)
{
    size_t sz = rsize(s);
    unsigned char pat = (unsigned char)(rnd(s) | 1);
    uint64_t k = rnd(s) % 100;
    unsigned char *p;
    if (k < 60) {
        p = malloc(sz);
    } else if (k < 75) {
        p = calloc(1, sz);
        if (p) CHECK(check_bytes(p, sz, 0), "calloc(%zu) not zero", sz);
    } else if (k < 90) {
        p = realloc(NULL, sz);
    } else {
        size_t align = (size_t)1 << (4 + rnd(s) % 10);   /* 16 .. 8192 */
        p = aligned_alloc(align, sz);
        CHECK(!p || ((uintptr_t)p & (align - 1)) == 0, "aligned_alloc(%zu, %zu) misaligned", align, sz);
    }
    CHECK(p != NULL, "allocation of %zu bytes failed", sz);
    if (!p) return 0;
    CHECK(((uintptr_t)p & 15) == 0, "block of %zu bytes not 16-byte aligned", sz);
    size_t u = malloc_usable_size(p);
    CHECK(u >= sz && u <= 3 * sz + 4096 + (2u << 20), "usable size %zu unreasonable for %zu", u, sz);
    memset(p, pat, sz);
    b->p = p; b->sz = sz; b->pat = pat;
    return 1;
}

int main(int argc, char **argv)
{
    uint64_t ops = 400000, seed = 1;
    if (getenv("STRESS_OPS")) ops = strtoull(getenv("STRESS_OPS"), NULL, 10);
    if (argc > 1) ops = strtoull(argv[1], NULL, 10);
    if (argc > 2) seed = strtoull(argv[2], NULL, 10);
    uint64_t s = seed * 0x9E3779B97F4A7C15ull + 1;
    struct blk *tab = calloc(SLOTS, sizeof *tab);

    for (uint64_t op = 0; op < ops && t_fail < 20; op++) {
        struct blk *b = &tab[rnd(&s) % SLOTS];
        if (!b->p) { alloc_into(b, &s); continue; }
        CHECK(check(b), "pattern mismatch in a %zu-byte block", b->sz);
        uint64_t k = rnd(&s) % 100;
        if (k < 45) {
            free(b->p);
            b->p = NULL;
        } else if (k < 90) {
            size_t nsz = rsize(&s);
            unsigned char *np = realloc(b->p, nsz);
            CHECK(np != NULL, "realloc to %zu failed", nsz);
            if (!np) continue;
            size_t keep = nsz < b->sz ? nsz : b->sz;
            CHECK(check_bytes(np, keep, b->pat), "realloc %zu -> %zu lost data", b->sz, nsz);
            CHECK(malloc_usable_size(np) >= nsz, "usable < size after realloc");
            memset(np, b->pat, nsz);
            b->p = np; b->sz = nsz;
        } else {
            free(b->p);
            alloc_into(b, &s);
        }
    }
    for (int i = 0; i < SLOTS; i++) if (tab[i].p) { CHECK(check(&tab[i]), "final pattern mismatch"); free(tab[i].p); }
    free(tab);
    fprintf(stderr, "stress: %llu ops, rss %ld kB\n", (unsigned long long)ops, t_rss_kb());
    T_END("stress");
}
