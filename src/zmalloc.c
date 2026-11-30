/*
 * zmalloc — a malloc for musl (Alpine) with a chunk/page/run layout in the
 * style of PHP's Zend Memory Manager, which gives memory back to the kernel.
 *
 *   - 2 MB chunks aligned to 2 MB, so free(p) finds its chunk by masking.
 *   - 4 KB pages; a 32-byte record per page at the start of each chunk.
 *   - 35 size classes (16..3072 B in 16-byte steps, 3.5..14 KB in jemalloc's
 *     1.25x steps), each kept in runs of 1-7 pages with a bump pointer and
 *     an intrusive free list per run.
 *   - 14 KB..2 MB blocks are runs of whole pages, first-fit in a bitmap.
 *   - Larger blocks are mmap'd directly, 2 MB aligned, 2 MB granular.
 *
 * Returning memory:
 *
 *   - a run whose last object is freed goes back to the chunk at once
 *     (except the one run a size class is currently allocating from);
 *   - free pages are "dirty" until purged; when dirty pages exceed
 *     ZMALLOC_RETAIN_KB they are madvise(MADV_DONTNEED)'d down to half the
 *     cap, whole empty chunks and long runs first, scattered pages only when
 *     2x over the cap;
 *   - a chunk with no live pages is unmapped unless it is one of the
 *     ZMALLOC_CACHE_CHUNKS empty chunks kept around;
 *   - malloc_trim(0) purges everything (a request-end hook for servers).
 *
 * Threads: one lock around every operation.  Meant for runtimes that
 * allocate from one thread at a time (PHP NTS, Ruby/Python with a GIL);
 * library threads only pay an uncontended atomic.  malloc_usable_size does
 * not take the lock.
 *
 * Build:  cc -O2 -shared -fPIC -fvisibility=hidden -o libzmalloc.so zmalloc.c
 *         -DZMALLOC_STATS : keep counters, print them at exit when ZMALLOC_STATS=1
 *                           (also exports zm_dump_stats() and zm_resident_kb() for probes)
 *         -DZMALLOC_DEBUG : poison freed memory, check free list membership
 * Env:    ZMALLOC_RETAIN_KB (16384), ZMALLOC_CACHE_CHUNKS (1),
 *         ZMALLOC_MADV (dontneed|free|none), ZMALLOC_STATS (0|1),
 *         ZMALLOC_THP (0|1: madvise(MADV_HUGEPAGE) on chunks; needs THP "madvise" or "always")
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MADV_FREE
#define MADV_FREE 8
#endif
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif

#define ZM_EXPORT   __attribute__((visibility("default")))

#ifdef ZMALLOC_REQUEST_HEAP
/* zmalloc-heap.c builds this file a second time as a separate heap with its
   own chunks, lock and state, under these names (see zmalloc.h) */
#define malloc             zmalloc_heap_malloc
#define free               zmalloc_heap_free
#define calloc             zmalloc_heap_calloc
#define realloc            zmalloc_heap_realloc
#define aligned_alloc      zmalloc_heap_aligned_alloc
#define memalign           zmalloc_heap_memalign
#define posix_memalign     zmalloc_heap_posix_memalign
#define malloc_usable_size zmalloc_heap_usable_size
#define malloc_trim        zmalloc_heap_trim
#define zm_dump_stats      zmalloc_heap_dump_stats
#define zm_resident_kb     zmalloc_heap_resident_kb
#endif
#define LIKELY(x)   __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

#define ZM_CHUNK_SIZE   ((size_t)2 << 20)
#define ZM_PAGE_SHIFT   12
#define ZM_PAGE_SIZE    ((size_t)1 << ZM_PAGE_SHIFT)
#define ZM_PAGES        ((unsigned)(ZM_CHUNK_SIZE / ZM_PAGE_SIZE))   /* 512 */
#define ZM_HDR_PAGES    5u                       /* 16 KB page records + chunk header */
#define ZM_USABLE_PAGES (ZM_PAGES - ZM_HDR_PAGES)                    /* 507 */
#define ZM_MAX_SMALL    14336u
#define ZM_MAX_LARGE    ((size_t)ZM_USABLE_PAGES * ZM_PAGE_SIZE)     /* 2076672 */
#define ZM_NBINS        35
#ifdef ZMALLOC_REQUEST_HEAP
#define ZM_MAGIC        0x5a4d5248u                                  /* "ZMRH": a free() of it fails */
#else
#define ZM_MAGIC        0x5a4d4d32u                                  /* "ZMM2" */
#endif
#define ZM_HUGE_BIN     1                                            /* 32 B bin for huge-block records */

/* ---------------------------------------------------------------- bins */

struct zm_bin_info {
    uint16_t size;   /* object size */
    uint16_t pages;  /* pages per run */
    uint16_t count;  /* objects per run */
    uint16_t limit;  /* count * size: bump allocation stops here */
};

#define B(sz, pg) { sz, pg, (pg * 4096) / sz, ((pg * 4096) / sz) * sz }
static const struct zm_bin_info zm_bins[ZM_NBINS] = {
    B(16, 1),   B(32, 1),   B(48, 1),   B(64, 1),   B(80, 1),   B(96, 1),   B(112, 1),  B(128, 1),
    B(160, 1),  B(192, 1),  B(224, 1),  B(256, 1),  B(320, 1),  B(384, 1),  B(448, 1),  B(512, 1),
    B(640, 1),  B(768, 1),  B(896, 1),  B(1024, 1),
    B(1280, 5), B(1536, 3), B(1792, 7), B(2048, 2), B(2560, 5), B(3072, 3),
    /* 3.5 KB .. 14 KB in runs, like jemalloc's classes: a 4097-byte request
       (Ruby's 4 KB string capacity plus terminator) costs 5 KB, not 8 KB */
    B(3584, 7), B(4096, 1), B(5120, 5), B(6144, 3), B(7168, 7), B(8192, 2), B(10240, 5), B(12288, 3), B(14336, 7),
};
#undef B

/* (size + 15) / 16  ->  bin index, filled in at init */
static uint8_t zm_size_bin[ZM_MAX_SMALL / 16 + 1];

/* ---------------------------------------------------------------- pages */

enum {
    PG_FREE       = 0,   /* free; dirty_map says whether it is still resident */
    PG_SRUN       = 2,   /* first page of a small-object run */
    PG_SRUN_CONT  = 3,   /* later page of a small-object run; len = distance back */
    PG_LRUN       = 4,   /* first page of a large block; len = pages */
    PG_LRUN_CONT  = 5,   /* later page of a large block */
};
#define PG_IN_AVAIL 0x80            /* SRUN is on its bin's avail list */
#define PG_KIND(pg) ((pg)->kind & 0x7f)

typedef struct zm_page zm_page;
struct zm_page {
    void    *free;    /* SRUN: intrusive list of freed slots */
    zm_page *next;    /* SRUN: bin avail list */
    zm_page *prev;
    uint16_t used;    /* SRUN: live objects */
    uint16_t bump;    /* SRUN: offset of the next never-used slot */
    uint16_t len;     /* run length in pages, or distance back to the run start */
    uint8_t  bin;
    uint8_t  kind;
};

typedef struct zm_chunk zm_chunk;
#define CH_EMPTY_COUNTED 1u   /* counted in H.empty_chunks */
#define CH_IN_AVAIL      2u   /* on H.achunks (has free pages) */
struct zm_chunk_hdr {
    uint32_t  magic;
    uint32_t  free_pages;
    uint32_t  dirty_pages;
    uint32_t  flags;
    zm_chunk *next, *prev;     /* all chunks, oldest first */
    zm_chunk *anext, *aprev;   /* chunks with free pages, oldest first */
    uint64_t  used_map[ZM_PAGES / 64];    /* bit set = page in use (header pages too) */
    uint64_t  dirty_map[ZM_PAGES / 64];   /* bit set = free page still resident */
};
struct zm_chunk {
    zm_page pages[ZM_PAGES];      /* 16 KB: pages 0..3 */
    struct zm_chunk_hdr hdr;      /* page 4 */
};

_Static_assert(sizeof(zm_page) == 32, "zm_page must be 32 bytes");
_Static_assert(sizeof(zm_chunk) <= ZM_HDR_PAGES * 4096, "chunk header exceeds its pages");
_Static_assert(offsetof(zm_chunk, hdr) == 4 * 4096, "page records must fill exactly 4 pages");

struct zm_huge {
    void *ptr;
    size_t size;      /* mapped size, page multiple */
    struct zm_huge *next;
};

/* ---------------------------------------------------------------- heap */

struct zm_stats {
    uint64_t malloc_calls, free_calls, realloc_calls, calloc_calls, memalign_calls;
    uint64_t small_allocs, large_allocs, huge_allocs;
    uint64_t runs_alloc, pages_alloc, pages_free;
    uint64_t purges, madvise_calls, madvise_pages;
    uint64_t chunks_mapped, chunks_unmapped, peak_chunks;
    uint64_t realloc_inplace, realloc_moved;
    uint64_t bin_allocs[ZM_NBINS];
};

static struct {
    int       init;
    int       madv;            /* MADV_DONTNEED, MADV_FREE or 0 = never purge */
    int       lazy;            /* purged with MADV_FREE: a purged page may keep its data */
    int       print_stats;
    int       thp;             /* ZM_THP=1: madvise(MADV_HUGEPAGE) on chunks and huge blocks */
    uintptr_t key;             /* second word of a freed small slot: a double free check */
    size_t    retain_pages;
    size_t    keep_pages;      /* request heap: cap on resident pages kept by the reset, 0 = none */
    double    avg_chunks;      /* request heap: running average of chunks in use at the peak */
    unsigned  req_peak;        /* request heap: most chunks in use since the last reset */
    unsigned  cache_env;       /* ZMALLOC_CACHE_CHUNKS */
    size_t    purge_next;      /* do not try purging again before dirty_pages reaches this */
    unsigned  cache_chunks;
    unsigned  chunks_count;
    unsigned  empty_chunks;
    size_t    dirty_pages;
    zm_page  *avail[ZM_NBINS];
    zm_chunk *chunks, *chunks_tail;
    zm_chunk *achunks, *achunks_tail;
    struct zm_huge *huge;
    struct zm_stats st;
} H;

#ifdef ZMALLOC_STATS
#define ST_INC(f)    (H.st.f++)
#define ST_ADD(f, n) (H.st.f += (n))
#else
#define ST_INC(f)    ((void)0)
#define ST_ADD(f, n) ((void)0)
#endif

/* ---------------------------------------------------------------- lock */

#if defined(ZMALLOC_REQUEST_HEAP) && !defined(ZMALLOC_HEAP_LOCKED)
/* The request heap serves one thread: PHP's request memory belongs to the
   thread running the request, and NTS PHP runs one.  No lock, as in ZendMM.
   Build with -DZMALLOC_HEAP_LOCKED for a runtime that shares it (ZTS). */
static inline void zm_lock(void) {}
static inline void zm_unlock(void) {}
#else
static volatile int zm_lk;

static inline void zm_lock(void)
{
    if (LIKELY(!__atomic_exchange_n(&zm_lk, 1, __ATOMIC_ACQUIRE)))
        return;
    for (int spins = 0;; spins++) {
        if (!__atomic_load_n(&zm_lk, __ATOMIC_RELAXED) &&
            !__atomic_exchange_n(&zm_lk, 1, __ATOMIC_ACQUIRE))
            return;
        if (spins >= 64) {
            sched_yield();
            spins = 0;
        }
    }
}

static inline void zm_unlock(void)
{
    __atomic_store_n(&zm_lk, 0, __ATOMIC_RELEASE);
}
#endif

/* ---------------------------------------------------------------- misc */

static void zm_fatal(const char *msg)
{
    (void)!write(2, "zmalloc: ", 9);
    (void)!write(2, msg, strlen(msg));
    (void)!write(2, "\n", 1);
    abort();
}

static long zm_env_long(const char *name, long def)
{
    const char *v = getenv(name);
    if (!v || !*v) return def;
    char *end;
    long r = strtol(v, &end, 10);
    return *end ? def : r;
}

static inline zm_chunk *zm_chunk_of(const void *p)
{
    return (zm_chunk *)((uintptr_t)p & ~(uintptr_t)(ZM_CHUNK_SIZE - 1));
}
static inline unsigned zm_page_idx(const zm_chunk *c, const void *p)
{
    return (unsigned)(((uintptr_t)p - (uintptr_t)c) >> ZM_PAGE_SHIFT);
}
static inline void *zm_page_addr(zm_chunk *c, unsigned i)
{
    return (char *)c + ((size_t)i << ZM_PAGE_SHIFT);
}
static inline unsigned zm_meta_idx(const zm_chunk *c, const zm_page *pg)
{
    return (unsigned)(pg - c->pages);
}
static inline void *zm_run_addr(zm_page *pg)
{
    zm_chunk *c = zm_chunk_of(pg);   /* metadata lives inside the chunk header */
    return zm_page_addr(c, zm_meta_idx(c, pg));
}

static inline void bm_set(uint64_t *m, unsigned start, unsigned n)
{
    for (unsigned i = start; i < start + n; i++) m[i >> 6] |= 1ull << (i & 63);
}
static inline void bm_clear(uint64_t *m, unsigned start, unsigned n)
{
    for (unsigned i = start; i < start + n; i++) m[i >> 6] &= ~(1ull << (i & 63));
}
static inline int bm_test(const uint64_t *m, unsigned i)
{
    return (int)((m[i >> 6] >> (i & 63)) & 1);
}
static inline unsigned bm_count(const uint64_t *m, unsigned start, unsigned n)
{
    unsigned c = 0;
    for (unsigned i = start; i < start + n; i++) c += bm_test(m, i);
    return c;
}

/* ---------------------------------------------------------------- mmap */

static void *zm_mmap(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

/* size is a page multiple, align a power of two >= page size */
static void *zm_mmap_aligned(size_t size, size_t align)
{
    void *p = zm_mmap(size);
    if (!p) return NULL;
    if (((uintptr_t)p & (align - 1)) == 0) return p;
    munmap(p, size);

    p = zm_mmap(size + align);
    if (!p) return NULL;
    uintptr_t a = ((uintptr_t)p + align - 1) & ~(uintptr_t)(align - 1);
    size_t head = a - (uintptr_t)p;
    size_t tail = align - head;
    if (head) munmap(p, head);
    if (tail) munmap((char *)a + size, tail);
    return (void *)a;
}

/* ---------------------------------------------------------------- chunk lists */

static void zm_avail_add(zm_chunk *c)
{
    c->hdr.flags |= CH_IN_AVAIL;
    c->hdr.anext = NULL;
    c->hdr.aprev = H.achunks_tail;
    if (H.achunks_tail) H.achunks_tail->hdr.anext = c; else H.achunks = c;
    H.achunks_tail = c;
}

static void zm_avail_remove(zm_chunk *c)
{
    if (c->hdr.aprev) c->hdr.aprev->hdr.anext = c->hdr.anext; else H.achunks = c->hdr.anext;
    if (c->hdr.anext) c->hdr.anext->hdr.aprev = c->hdr.aprev; else H.achunks_tail = c->hdr.aprev;
    c->hdr.anext = c->hdr.aprev = NULL;
    c->hdr.flags &= ~CH_IN_AVAIL;
}

static zm_chunk *zm_chunk_new(void)
{
    zm_chunk *c = zm_mmap_aligned(ZM_CHUNK_SIZE, ZM_CHUNK_SIZE);
    if (UNLIKELY(!c)) return NULL;
    if (H.thp) madvise(c, ZM_CHUNK_SIZE, MADV_HUGEPAGE);   /* one fault per chunk instead of 512 */
    /* fresh mapping: pages[] are zero = PG_FREE, dirty_map is zero = clean */
    c->hdr.magic = ZM_MAGIC;
    c->hdr.free_pages = ZM_USABLE_PAGES;
    c->hdr.dirty_pages = 0;
    c->hdr.flags = 0;
    c->hdr.used_map[0] = (1ull << ZM_HDR_PAGES) - 1;
    c->hdr.next = NULL;
    c->hdr.prev = H.chunks_tail;
    if (H.chunks_tail) H.chunks_tail->hdr.next = c; else H.chunks = c;
    H.chunks_tail = c;
    zm_avail_add(c);
    H.chunks_count++;
    ST_INC(chunks_mapped);
#ifdef ZMALLOC_STATS
    if (H.chunks_count > H.st.peak_chunks) H.st.peak_chunks = H.chunks_count;
#endif
    return c;
}

static void zm_chunk_unmap(zm_chunk *c)
{
    if (c->hdr.prev) c->hdr.prev->hdr.next = c->hdr.next; else H.chunks = c->hdr.next;
    if (c->hdr.next) c->hdr.next->hdr.prev = c->hdr.prev; else H.chunks_tail = c->hdr.prev;
    if (c->hdr.flags & CH_IN_AVAIL) zm_avail_remove(c);
    if (c->hdr.flags & CH_EMPTY_COUNTED) H.empty_chunks--;
    H.dirty_pages -= c->hdr.dirty_pages;
    H.chunks_count--;
    ST_INC(chunks_unmapped);
    munmap(c, ZM_CHUNK_SIZE);
}

/* first-fit search for n consecutive free pages */
static int zm_find_run(const zm_chunk *c, unsigned n, unsigned *start)
{
    unsigned i = ZM_HDR_PAGES, run = 0, run_start = 0;
    while (i < ZM_PAGES) {
        unsigned off = i & 63, avail = 64 - off;
        uint64_t w = c->hdr.used_map[i >> 6] >> off;   /* bit 0 = page i, 1 = used */
        if (w & 1) {
            uint64_t nw = ~w;
            unsigned ones = nw ? (unsigned)__builtin_ctzll(nw) : 64;
            if (ones > avail) ones = avail;
            i += ones;
            run = 0;
        } else {
            unsigned zeros = w ? (unsigned)__builtin_ctzll(w) : avail;
            if (!run) run_start = i;
            run += zeros;
            i += zeros;
            if (run >= n) {
                *start = run_start;
                return 1;
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- purge */

/* Give a free range back to the kernel.  The caller clears its dirty bits only
   when this succeeds: calloc() skips the memset for pages whose bits are clear,
   so a range the kernel refused must stay dirty.  A refusal (MADV_FREE on a
   kernel before 4.5, for example) turns purging off for good. */
static int zm_release(void *p, size_t len)
{
    int saved = errno;
    if (!H.madv) return 0;   /* 0 is MADV_NORMAL, which releases nothing */
    if (madvise(p, len, H.madv) == 0) return 1;
    errno = saved;   /* free() must not change errno */
    H.madv = 0;
    return 0;
}

/* release dirty runs of at least minrun pages until at most target dirty pages remain */
static void zm_purge_pass(size_t target, unsigned minrun)
{
    for (zm_chunk *c = H.chunks; c && H.madv && H.dirty_pages > target; c = c->hdr.next) {
        if (!c->hdr.dirty_pages) continue;
        unsigned i = ZM_HDR_PAGES;
        while (i < ZM_PAGES && H.madv && H.dirty_pages > target) {
            uint64_t w = c->hdr.dirty_map[i >> 6] >> (i & 63);
            if (!w) { i = (i | 63) + 1; continue; }        /* no dirty page left in this word */
            i += (unsigned)__builtin_ctzll(w);
            unsigned j = i;
            while (j < ZM_PAGES && bm_test(c->hdr.dirty_map, j)) j++;
            unsigned n = j - i;
            if (n >= minrun && zm_release(zm_page_addr(c, i), (size_t)n * ZM_PAGE_SIZE)) {
                bm_clear(c->hdr.dirty_map, i, n);
                c->hdr.dirty_pages -= n;
                H.dirty_pages -= n;
                ST_INC(madvise_calls);
                ST_ADD(madvise_pages, n);
            }
            i = j;
        }
    }
}

/* release the whole body of every empty chunk that still has dirty pages: one call per chunk */
static void zm_purge_empty_chunks(size_t target)
{
    for (zm_chunk *c = H.chunks; c && H.madv && H.dirty_pages > target; c = c->hdr.next) {
        if (c->hdr.free_pages != ZM_USABLE_PAGES || !c->hdr.dirty_pages) continue;
        if (!zm_release(zm_page_addr(c, ZM_HDR_PAGES), (size_t)ZM_USABLE_PAGES * ZM_PAGE_SIZE))
            break;
        memset(c->hdr.dirty_map, 0, sizeof c->hdr.dirty_map);
        H.dirty_pages -= c->hdr.dirty_pages;
        ST_INC(madvise_calls);
        ST_ADD(madvise_pages, c->hdr.dirty_pages);
        c->hdr.dirty_pages = 0;
    }
}

/* release every free run that contains a dirty page, clean pages included, so
   scattered dirty pages cost one call per free run instead of one per page */
static void zm_purge_free_runs(size_t target)
{
    for (zm_chunk *c = H.chunks; c && H.madv && H.dirty_pages > target; c = c->hdr.next) {
        if (!c->hdr.dirty_pages) continue;
        unsigned i = ZM_HDR_PAGES;
        while (i < ZM_PAGES && H.madv && H.dirty_pages > target) {
            if (bm_test(c->hdr.used_map, i)) { i++; continue; }
            unsigned j = i;
            while (j < ZM_PAGES && !bm_test(c->hdr.used_map, j)) j++;
            unsigned dirty = bm_count(c->hdr.dirty_map, i, j - i);
            if (dirty && zm_release(zm_page_addr(c, i), (size_t)(j - i) * ZM_PAGE_SIZE)) {
                bm_clear(c->hdr.dirty_map, i, j - i);
                c->hdr.dirty_pages -= dirty;
                H.dirty_pages -= dirty;
                ST_INC(madvise_calls);
                ST_ADD(madvise_pages, dirty);
            }
            i = j;
        }
    }
}

static void zm_purge(void)
{
    if (!H.madv) return;
    ST_INC(purges);
    size_t target = H.retain_pages / 2;
    zm_purge_empty_chunks(target);                    /* cheapest: 2 MB per call */
    zm_purge_pass(target, 4);                         /* coalesced dirty runs */
    if (H.dirty_pages > 2 * H.retain_pages)
        zm_purge_free_runs(target);                   /* far over: scattered pages, by free run */
    /* if the target was not reached, wait for half a cap more before scanning again */
    H.purge_next = H.dirty_pages > H.retain_pages ? H.dirty_pages + H.retain_pages / 2 : H.retain_pages;
}

/* ---------------------------------------------------------------- pages */

static inline void zm_pages_claimed(zm_chunk *c, unsigned start, unsigned n)
{
    unsigned dirty = bm_count(c->hdr.dirty_map, start, n);
    if (dirty) {
        bm_clear(c->hdr.dirty_map, start, n);
        c->hdr.dirty_pages -= dirty;
        H.dirty_pages -= dirty;
    }
    bm_set(c->hdr.used_map, start, n);
    if (c->hdr.flags & CH_EMPTY_COUNTED) {
        c->hdr.flags &= ~CH_EMPTY_COUNTED;
        H.empty_chunks--;
    }
#ifdef ZMALLOC_REQUEST_HEAP
    if (H.chunks_count - H.empty_chunks > H.req_peak) H.req_peak = H.chunks_count - H.empty_chunks;
#endif
    c->hdr.free_pages -= n;
    if (!c->hdr.free_pages) zm_avail_remove(c);
    ST_ADD(pages_alloc, n);
}

/* claim n pages; *clean = 1 when all of them are known to be zero */
static void *zm_pages_alloc(unsigned n, zm_chunk **cp, unsigned *sp, int *clean)
{
    zm_chunk *c;
    unsigned start;
    for (c = H.achunks; c; c = c->hdr.anext)
        if (c->hdr.free_pages >= n && zm_find_run(c, n, &start))
            goto found;
    c = zm_chunk_new();
    if (UNLIKELY(!c)) return NULL;
    start = ZM_HDR_PAGES;
found:
    if (clean) *clean = bm_count(c->hdr.dirty_map, start, n) == 0;
    zm_pages_claimed(c, start, n);
    *cp = c;
    *sp = start;
    return zm_page_addr(c, start);
}

static void zm_pages_free(zm_chunk *c, unsigned start, unsigned n)
{
    for (unsigned i = start; i < start + n; i++)
        c->pages[i].kind = PG_FREE;
    bm_clear(c->hdr.used_map, start, n);
    bm_set(c->hdr.dirty_map, start, n);
    if (!(c->hdr.flags & CH_IN_AVAIL)) zm_avail_add(c);
    c->hdr.free_pages += n;
    c->hdr.dirty_pages += n;
    H.dirty_pages += n;
    ST_ADD(pages_free, n);

    if (c->hdr.free_pages == ZM_USABLE_PAGES) {
        if (H.empty_chunks >= H.cache_chunks) {
            zm_chunk_unmap(c);
            return;
        }
        c->hdr.flags |= CH_EMPTY_COUNTED;
        H.empty_chunks++;
    }
    if (H.dirty_pages > H.retain_pages && H.dirty_pages >= H.purge_next)
        zm_purge();
}

/* ---------------------------------------------------------------- small */

static void *zm_alloc_small(unsigned bin)
{
    const struct zm_bin_info *bi = &zm_bins[bin];
    zm_page *pg = H.avail[bin];

    if (UNLIKELY(!pg)) {
        zm_chunk *c;
        unsigned s;
        if (!zm_pages_alloc(bi->pages, &c, &s, NULL)) return NULL;
        pg = &c->pages[s];
        pg->free = NULL;
        pg->next = pg->prev = NULL;
        pg->used = 0;
        pg->bump = 0;
        pg->len = bi->pages;
        pg->bin = (uint8_t)bin;
        pg->kind = PG_SRUN | PG_IN_AVAIL;
        for (unsigned k = 1; k < bi->pages; k++) {
            c->pages[s + k].kind = PG_SRUN_CONT;
            c->pages[s + k].len = (uint16_t)k;
            c->pages[s + k].bin = (uint8_t)bin;
        }
        H.avail[bin] = pg;
        ST_INC(runs_alloc);
    }

    void *p;
    if (pg->free) {
        p = pg->free;
        pg->free = *(void **)p;
    } else {
        p = (char *)zm_run_addr(pg) + pg->bump;
        pg->bump += bi->size;
    }
    ((uintptr_t *)p)[1] = 0;   /* not the double free key, whatever the slot held */
    pg->used++;

    if (UNLIKELY(!pg->free && pg->bump >= bi->limit)) {
        /* run is full: drop it from the avail list (it is the head) */
        H.avail[bin] = pg->next;
        if (pg->next) pg->next->prev = NULL;
        pg->next = NULL;
        pg->kind &= (uint8_t)~PG_IN_AVAIL;
    }
    ST_INC(small_allocs);
    ST_INC(bin_allocs[bin]);
    return p;
}

static void zm_free_small(zm_chunk *c, zm_page *pg, unsigned idx, void *p)
{
    unsigned bin = pg->bin;
    /* A run with no live object (the bin's kept run) cannot hold p. */
    if (UNLIKELY(pg->used == 0)) zm_fatal("free(): double free");
#ifdef ZMALLOC_DEBUG
    {
        size_t off = (char *)p - (char *)zm_page_addr(c, idx);
        if (off % zm_bins[bin].size || off >= pg->bump)
            zm_fatal("free(): pointer is not the start of an object");
        for (void *q = pg->free; q; q = *(void **)q)
            if (q == p) zm_fatal("free(): double free");
        memset(p, 0xdd, zm_bins[bin].size);
    }
#endif
    /* A freed slot holds the key in its second word.  A slot that holds it is
       a double free, or a live object whose data happens to match: the run's
       free list decides.  The walk is bounded, so a list broken by a write
       after free cannot loop. */
    if (UNLIKELY(((uintptr_t *)p)[1] == H.key)) {
        unsigned n = zm_bins[bin].count;
        for (void *q = pg->free; q && n; q = *(void **)q, n--)
            if (q == p) zm_fatal("free(): double free");
    }
    *(void **)p = pg->free;
    ((uintptr_t *)p)[1] = H.key;
    pg->free = p;

    if (--pg->used == 0) {
        if ((pg->kind & PG_IN_AVAIL) && H.avail[bin] == pg && pg->next == NULL) {
            /* the bin's only run: keep it, reset to sequential bump allocation */
            pg->free = NULL;
            pg->bump = 0;
            return;
        }
        if (pg->kind & PG_IN_AVAIL) {
            if (pg->prev) pg->prev->next = pg->next; else H.avail[bin] = pg->next;
            if (pg->next) pg->next->prev = pg->prev;
        }
        zm_pages_free(c, idx, pg->len);
    } else if (!(pg->kind & PG_IN_AVAIL)) {
        /* was full, now has a slot: back onto the avail list */
        pg->prev = NULL;
        pg->next = H.avail[bin];
        if (pg->next) pg->next->prev = pg;
        H.avail[bin] = pg;
        pg->kind |= PG_IN_AVAIL;
    }
}

/* ---------------------------------------------------------------- large */

static inline unsigned zm_pages_for(size_t size)
{
    return (unsigned)((size + ZM_PAGE_SIZE - 1) >> ZM_PAGE_SHIFT);
}

static void *zm_alloc_large(size_t size, int *clean)
{
    unsigned n = zm_pages_for(size);
    zm_chunk *c;
    unsigned s;
    void *p = zm_pages_alloc(n, &c, &s, clean);
    if (UNLIKELY(!p)) return NULL;
    zm_page *pg = &c->pages[s];
    pg->free = (void *)(uintptr_t)size;   /* requested size, for statistics only */
    pg->next = pg->prev = NULL;
    pg->used = 0;
    pg->bump = 0;
    pg->bin = 0;
    pg->len = (uint16_t)n;
    pg->kind = PG_LRUN;
    for (unsigned k = 1; k < n; k++) {
        c->pages[s + k].kind = PG_LRUN_CONT;
        c->pages[s + k].len = (uint16_t)k;
    }
    ST_INC(large_allocs);
    return p;
}

/* grow a large block in place if the pages after it are free */
static int zm_try_grow_large(zm_chunk *c, unsigned i, unsigned on, unsigned n)
{
    if (i + n > ZM_PAGES || c->hdr.free_pages < n - on) return 0;
    for (unsigned k = i + on; k < i + n; k++)
        if (bm_test(c->hdr.used_map, k)) return 0;
    for (unsigned k = i + on; k < i + n; k++) {
        c->pages[k].kind = PG_LRUN_CONT;
        c->pages[k].len = (uint16_t)(k - i);
    }
    zm_pages_claimed(c, i + on, n - on);
    c->pages[i].len = (uint16_t)n;
    return 1;
}

/* ---------------------------------------------------------------- huge */

static void zm_free_ptr(void *p);

/* Huge mappings are rounded up to 2 MB multiples, as ZendMM does: untouched
   tail pages cost no RSS, and a buffer that grows in small steps (PHP's
   smart_str grows 4 KB at a time) then needs a syscall every 2 MB instead of
   every step. */
static inline size_t zm_huge_map_size(size_t size)
{
    return (size + ZM_CHUNK_SIZE - 1) & ~(ZM_CHUNK_SIZE - 1);
}

static void *zm_alloc_huge(size_t size, size_t align)
{
    size_t map = zm_huge_map_size(size);
    if (align < ZM_CHUNK_SIZE) align = ZM_CHUNK_SIZE;
    struct zm_huge *h = zm_alloc_small(ZM_HUGE_BIN);
    if (UNLIKELY(!h)) return NULL;
    void *p = zm_mmap_aligned(map, align);
    if (UNLIKELY(!p)) {
        zm_free_ptr(h);
        return NULL;
    }
    if (H.thp) madvise(p, map, MADV_HUGEPAGE);
    h->ptr = p;
    h->size = map;
    h->next = H.huge;
    H.huge = h;
    ST_INC(huge_allocs);
    return p;
}

static struct zm_huge **zm_huge_find(const void *p)
{
    for (struct zm_huge **pp = &H.huge; *pp; pp = &(*pp)->next)
        if ((*pp)->ptr == p) return pp;
    return NULL;
}

static void zm_free_huge(void *p)
{
    struct zm_huge **pp = zm_huge_find(p);
    if (UNLIKELY(!pp)) zm_fatal("free(): unknown huge block");
    struct zm_huge *h = *pp;
    *pp = h->next;
    munmap(h->ptr, h->size);
    zm_free_ptr(h);
}

/* ---------------------------------------------------------------- dispatch */

static void *zm_malloc_locked(size_t size)
{
    if (LIKELY(size <= ZM_MAX_SMALL))
        return zm_alloc_small(zm_size_bin[(size + 15) >> 4]);
    if (size <= ZM_MAX_LARGE)
        return zm_alloc_large(size, NULL);
    return zm_alloc_huge(size, 0);
}

static void zm_free_ptr(void *p)
{
    zm_chunk *c = zm_chunk_of(p);
    if (UNLIKELY((void *)c == p)) {
        zm_free_huge(p);
        return;
    }
    if (UNLIKELY(c->hdr.magic != ZM_MAGIC)) zm_fatal("free(): pointer not from zmalloc");
    unsigned i = zm_page_idx(c, p);
    zm_page *pg = &c->pages[i];
    switch (PG_KIND(pg)) {
    case PG_SRUN_CONT:
        i -= pg->len;
        pg = &c->pages[i];
        /* fall through */
    case PG_SRUN:
        zm_free_small(c, pg, i, p);
        break;
    case PG_LRUN:
        if (UNLIKELY(p != zm_page_addr(c, i))) zm_fatal("free(): pointer inside a block");
#ifdef ZMALLOC_DEBUG
        memset(p, 0xdd, (size_t)pg->len * ZM_PAGE_SIZE);
#endif
        zm_pages_free(c, i, pg->len);
        break;
    default:
        zm_fatal("free(): invalid pointer");
    }
}

static size_t zm_usable_locked(const void *p)
{
    zm_chunk *c = zm_chunk_of(p);
    if ((void *)c == p) {
        struct zm_huge **pp = zm_huge_find(p);
        return pp ? (*pp)->size : 0;
    }
    if (c->hdr.magic != ZM_MAGIC) return 0;
    unsigned i = zm_page_idx(c, p);
    zm_page *pg = &c->pages[i];
    switch (PG_KIND(pg)) {
    case PG_SRUN_CONT: pg = &c->pages[i - pg->len]; /* fall through */
    case PG_SRUN:      return zm_bins[pg->bin].size;
    case PG_LRUN:      return (size_t)pg->len * ZM_PAGE_SIZE;
    default:           return 0;
    }
}

static void *zm_realloc_locked(void *p, size_t size)
{
    zm_chunk *c = zm_chunk_of(p);
    size_t old;

    if ((void *)c == p) {
        struct zm_huge **pp = zm_huge_find(p);
        if (UNLIKELY(!pp)) zm_fatal("realloc(): unknown huge block");
        struct zm_huge *h = *pp;
        old = h->size;
        if (size > ZM_MAX_LARGE) {
            size_t map = zm_huge_map_size(size);
            if (map == old) return p;
            if (map < old) {
                munmap((char *)p + map, old - map);
                h->size = map;
                ST_INC(realloc_inplace);
                return p;
            }
            /* grow: reserve an aligned range and move the pages there without copying */
            void *np = zm_mmap_aligned(map, ZM_CHUNK_SIZE);
            if (np) {
                void *r = mremap(p, old, map, MREMAP_MAYMOVE | MREMAP_FIXED, np);
                if (r == np) {
                    h->ptr = np;
                    h->size = map;
                    ST_INC(realloc_inplace);
                    return np;
                }
                munmap(np, map);
            }
        }
        goto move;
    }

    if (UNLIKELY(c->hdr.magic != ZM_MAGIC)) zm_fatal("realloc(): pointer not from zmalloc");
    unsigned i = zm_page_idx(c, p);
    zm_page *pg = &c->pages[i];
    switch (PG_KIND(pg)) {
    case PG_SRUN_CONT:
        pg = &c->pages[i - pg->len];
        /* fall through */
    case PG_SRUN:
        old = zm_bins[pg->bin].size;
        if (size <= ZM_MAX_SMALL && zm_size_bin[(size + 15) >> 4] == pg->bin) {
            ST_INC(realloc_inplace);
            return p;
        }
        break;
    case PG_LRUN: {
        if (UNLIKELY(p != zm_page_addr(c, i))) zm_fatal("realloc(): pointer inside a block");
        unsigned on = pg->len;
        old = (size_t)on * ZM_PAGE_SIZE;
        if (size > ZM_MAX_SMALL && size <= ZM_MAX_LARGE) {
            unsigned n = zm_pages_for(size);
            if (n == on) { pg->free = (void *)(uintptr_t)size; ST_INC(realloc_inplace); return p; }
            if (n < on) {
                zm_pages_free(c, i + n, on - n);
                pg->len = (uint16_t)n;
                pg->free = (void *)(uintptr_t)size;
                ST_INC(realloc_inplace);
                return p;
            }
            if (zm_try_grow_large(c, i, on, n)) { pg->free = (void *)(uintptr_t)size; ST_INC(realloc_inplace); return p; }
        }
        break;
    }
    default:
        zm_fatal("realloc(): invalid pointer");
    }

move:
    {
        void *np = zm_malloc_locked(size);
        if (UNLIKELY(!np)) return NULL;
        memcpy(np, p, old < size ? old : size);
        zm_free_ptr(p);
        ST_INC(realloc_moved);
        return np;
    }
}

static void *zm_memalign_locked(size_t align, size_t size)
{
    if (align <= 16) return zm_malloc_locked(size);
    if (align <= 1024 && size <= ZM_MAX_SMALL) {
        /* runs are page aligned and slots sit at k*size, so a bin whose size
           is a multiple of align gives aligned slots for free */
        for (unsigned b = zm_size_bin[(size + 15) >> 4]; b < ZM_NBINS; b++)
            if (zm_bins[b].size % align == 0)
                return zm_alloc_small(b);
    }
    if (align <= ZM_PAGE_SIZE && size <= ZM_MAX_LARGE)
        return zm_alloc_large(size ? size : 1, NULL);
    return zm_alloc_huge(size ? size : 1, align);
}

/* ---------------------------------------------------------------- init / stats */

static void zm_init(void)
{
    unsigned b = 0;
    for (unsigned i = 0; i <= ZM_MAX_SMALL / 16; i++) {
        while (zm_bins[b].size < i * 16) b++;
        zm_size_bin[i] = (uint8_t)b;
    }
    long kb = zm_env_long("ZMALLOC_RETAIN_KB", 16384);
    H.retain_pages = kb <= 0 ? 0 : (size_t)kb * 1024 / ZM_PAGE_SIZE;
    H.purge_next = H.retain_pages;
    long cc = zm_env_long("ZMALLOC_CACHE_CHUNKS", 1);
    H.cache_chunks = H.cache_env = cc <= 0 ? 0 : (unsigned)cc;
#ifdef ZMALLOC_REQUEST_HEAP
    kb = zm_env_long("ZMALLOC_HEAP_KEEP_KB", 0);
    H.keep_pages = kb <= 0 ? 0 : (size_t)kb * 1024 / ZM_PAGE_SIZE;
    H.avg_chunks = 1;
    /* without a cap nothing is purged during a request either: memory goes
       back at the reset, as with ZendMM */
    if (!H.keep_pages) H.retain_pages = H.purge_next = (size_t)-1 / 2;
#endif
    H.madv = MADV_DONTNEED;
    const char *m = getenv("ZMALLOC_MADV");
    if (m) {
        if (!strcmp(m, "free")) H.madv = MADV_FREE;
        else if (!strcmp(m, "none")) H.madv = 0;
    }
    H.lazy = H.madv == MADV_FREE;   /* stays set if purging is turned off later */
    /* The layout assumes 4 KB pages.  With larger kernel pages, madvise()
       rounds a range up to whole kernel pages and would also release live
       pages after a free run, or refuses a range that does not start on a
       kernel page.  Purging stays off there; empty chunks are still unmapped,
       because 2 MB is a multiple of every page size. */
    if (sysconf(_SC_PAGESIZE) != (long)ZM_PAGE_SIZE) H.madv = 0;
    H.print_stats = zm_env_long("ZMALLOC_STATS", 0) != 0;
    H.thp = zm_env_long("ZMALLOC_THP", 0) != 0;
    /* not a secret: a match only starts the free list walk that confirms it */
    H.key = (((uintptr_t)&H ^ (uintptr_t)0x7a6d616c6c6f63ull) * (uintptr_t)0x9e3779b97f4a7c15ull) | 1;
    H.init = 1;
}

#ifdef ZMALLOC_STATS
static char *zm_fmt_u(char *p, uint64_t v)
{
    char tmp[24];
    int n = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = tmp[--n];
    return p;
}
static char *zm_fmt_s(char *p, const char *s)
{
    while (*s) *p++ = *s++;
    return p;
}
#define F(name, val) (p = zm_fmt_s(p, " zm_" name "="), p = zm_fmt_u(p, (val)))

static void zm_print_stats(void)
{
    static char buf[8192];
    char *p = buf;
    p = zm_fmt_s(p, "ZMALLOC:");
    F("mallocs", H.st.malloc_calls);  F("frees", H.st.free_calls);
    F("reallocs", H.st.realloc_calls); F("callocs", H.st.calloc_calls);
    F("memaligns", H.st.memalign_calls);
    F("small", H.st.small_allocs);    F("large", H.st.large_allocs);   F("huge", H.st.huge_allocs);
    F("runs", H.st.runs_alloc);       F("pages_alloc", H.st.pages_alloc); F("pages_free", H.st.pages_free);
    F("purges", H.st.purges);         F("madvise_calls", H.st.madvise_calls); F("madvise_pages", H.st.madvise_pages);
    F("chunks_mapped", H.st.chunks_mapped); F("chunks_unmapped", H.st.chunks_unmapped);
    F("peak_chunks", H.st.peak_chunks); F("chunks_now", H.chunks_count);
    F("dirty_pages_now", H.dirty_pages);
    {
        /* where the mapped pages are: small runs (and how full), large blocks, free */
        uint64_t srun_pages = 0, srun_live = 0, srun_cap = 0, sruns = 0, lrun_pages = 0, free_pages = 0, huge_kb = 0, nhuge = 0;
        uint64_t res_total = 0, res_free_dirty = 0, res_free_clean = 0, res_used = 0, lrun_req = 0, lrun_hist[17] = {0};
        for (zm_chunk *c = H.chunks; c; c = c->hdr.next) {
            static unsigned char vec[ZM_PAGES];
            int have_vec = mincore(c, ZM_CHUNK_SIZE, vec) == 0;
            for (unsigned i = ZM_HDR_PAGES; i < ZM_PAGES; i++) {
                zm_page *pg = &c->pages[i];
                int res = have_vec ? (vec[i] & 1) : 0;
                res_total += res;
                switch (PG_KIND(pg)) {
                case PG_SRUN:
                    sruns++;
                    srun_pages += pg->len;
                    srun_live += (uint64_t)pg->used * zm_bins[pg->bin].size;
                    srun_cap += (uint64_t)zm_bins[pg->bin].count * zm_bins[pg->bin].size;
                    res_used += res;
                    break;
                case PG_LRUN:
                    lrun_pages += pg->len; res_used += res;
                    lrun_req += (uintptr_t)pg->free;
                    if (pg->len <= 16) lrun_hist[pg->len]++; else lrun_hist[0]++;
                    break;
                case PG_FREE:
                    free_pages++;
                    if (bm_test(c->hdr.dirty_map, i)) res_free_dirty += res; else res_free_clean += res;
                    break;
                default: res_used += res; break;
                }
            }
        }
        F("resident_pages", res_total); F("resident_used_pages", res_used);
        F("resident_free_dirty", res_free_dirty); F("resident_free_clean", res_free_clean);
        for (struct zm_huge *h = H.huge; h; h = h->next) { nhuge++; huge_kb += h->size / 1024; }
        F("sruns_now", sruns); F("srun_pages_now", srun_pages);
        F("srun_live_kb", srun_live / 1024); F("srun_cap_kb", srun_cap / 1024);
        F("lrun_pages_now", lrun_pages); F("lrun_req_kb", lrun_req / 1024); F("free_pages_now", free_pages);
        p = zm_fmt_s(p, " zm_lrun_hist=");
        for (unsigned k = 1; k <= 16; k++) { p = zm_fmt_u(p, lrun_hist[k]); *p++ = ','; }
        p = zm_fmt_u(p, lrun_hist[0]);
        F("huge_now", nhuge); F("huge_kb_now", huge_kb);
    }
    F("realloc_inplace", H.st.realloc_inplace); F("realloc_moved", H.st.realloc_moved);
    p = zm_fmt_s(p, "\nZMALLOC:zm_bins=");
    for (unsigned b = 0; b < ZM_NBINS; b++) {
        p = zm_fmt_u(p, zm_bins[b].size);
        *p++ = ':';
        p = zm_fmt_u(p, H.st.bin_allocs[b]);
        *p++ = b + 1 < ZM_NBINS ? ',' : '\n';
    }
    (void)!write(2, buf, (size_t)(p - buf));
}
#undef F
#endif

#ifdef ZMALLOC_STATS
/* resident pages inside chunks and huge blocks, in kB (mincore); for probes */
ZM_EXPORT size_t zm_resident_kb(void)
{
    static unsigned char vec[ZM_PAGES];
    size_t res = 0;
    zm_lock();
    for (zm_chunk *c = H.chunks; c; c = c->hdr.next)
        if (mincore(c, ZM_CHUNK_SIZE, vec) == 0)
            for (unsigned i = 0; i < ZM_PAGES; i++) res += vec[i] & 1;
    for (struct zm_huge *h = H.huge; h; h = h->next)
        for (size_t off = 0; off < h->size; off += ZM_CHUNK_SIZE)
            if (mincore((char *)h->ptr + off, ZM_CHUNK_SIZE < h->size - off ? ZM_CHUNK_SIZE : h->size - off, vec) == 0)
                for (unsigned i = 0; i < (ZM_CHUNK_SIZE < h->size - off ? ZM_CHUNK_SIZE : h->size - off) / ZM_PAGE_SIZE; i++) res += vec[i] & 1;
    zm_unlock();
    return res * (ZM_PAGE_SIZE / 1024);
}
#endif

#ifdef ZMALLOC_STATS
/* print the stats line now (probes call this through dlsym) */
ZM_EXPORT void zm_dump_stats(void)
{
    zm_lock();
    zm_print_stats();
    zm_unlock();
}
#endif

static void zm_atfork_prepare(void) { zm_lock(); }
static void zm_atfork_release(void) { zm_unlock(); }

__attribute__((constructor)) static void zm_ctor(void)
{
    /* pthread_atfork may call malloc: register outside the lock */
    pthread_atfork(zm_atfork_prepare, zm_atfork_release, zm_atfork_release);
}

__attribute__((destructor)) static void zm_dtor(void)
{
#ifdef ZMALLOC_STATS
    static int reported;
    if (H.print_stats && !reported++) zm_print_stats();
#endif
}

/* ---------------------------------------------------------------- public API */

#define ZM_ENTER() do { zm_lock(); if (UNLIKELY(!H.init)) zm_init(); } while (0)

ZM_EXPORT void *malloc(size_t size)
{
    if (UNLIKELY(size > (size_t)PTRDIFF_MAX)) { errno = ENOMEM; return NULL; }
    ZM_ENTER();
    ST_INC(malloc_calls);
    void *p = zm_malloc_locked(size);
    zm_unlock();
    if (UNLIKELY(!p)) errno = ENOMEM;
    return p;
}

ZM_EXPORT void free(void *p)
{
    if (!p) return;
    zm_lock();
    if (UNLIKELY(!H.init)) zm_fatal("free() before any allocation");
    ST_INC(free_calls);
    zm_free_ptr(p);
    zm_unlock();
}

ZM_EXPORT void *calloc(size_t n, size_t m)
{
    if (n && m > SIZE_MAX / n) { errno = ENOMEM; return NULL; }
    size_t size = n * m;
    if (UNLIKELY(size > (size_t)PTRDIFF_MAX)) { errno = ENOMEM; return NULL; }
    ZM_ENTER();
    ST_INC(calloc_calls);
    void *p;
    int need_zero = 1;
    if (size <= ZM_MAX_SMALL) {
        p = zm_alloc_small(zm_size_bin[(size + 15) >> 4]);
    } else if (size <= ZM_MAX_LARGE) {
        int clean = 0;
        p = zm_alloc_large(size, &clean);
        /* with MADV_FREE a purged page may still hold old data; otherwise clean == zero */
        if (clean && !H.lazy) need_zero = 0;
    } else {
        p = zm_alloc_huge(size, 0);   /* fresh mmap is zero */
        need_zero = 0;
    }
    zm_unlock();
    if (UNLIKELY(!p)) { errno = ENOMEM; return NULL; }
    if (need_zero) memset(p, 0, size);
    return p;
}

ZM_EXPORT void *realloc(void *p, size_t size)
{
    if (!p) return malloc(size);
    if (UNLIKELY(size > (size_t)PTRDIFF_MAX)) { errno = ENOMEM; return NULL; }
    zm_lock();
    if (UNLIKELY(!H.init)) zm_fatal("realloc() before any allocation");
    ST_INC(realloc_calls);
    void *r = zm_realloc_locked(p, size);
    zm_unlock();
    if (UNLIKELY(!r)) errno = ENOMEM;
    return r;
}

ZM_EXPORT void *aligned_alloc(size_t align, size_t size)
{
    if (!align || (align & (align - 1))) { errno = EINVAL; return NULL; }
    if (UNLIKELY(size > (size_t)PTRDIFF_MAX || align > (size_t)PTRDIFF_MAX)) { errno = ENOMEM; return NULL; }
    ZM_ENTER();
    ST_INC(memalign_calls);
    void *p = zm_memalign_locked(align, size);
    zm_unlock();
    if (UNLIKELY(!p)) errno = ENOMEM;
    return p;
}

ZM_EXPORT void *memalign(size_t align, size_t size)
{
    return aligned_alloc(align, size);
}

ZM_EXPORT int posix_memalign(void **res, size_t align, size_t size)
{
    if (align < sizeof(void *) || (align & (align - 1))) return EINVAL;
    void *p = aligned_alloc(align, size);
    if (!p) return ENOMEM;
    *res = p;
    return 0;
}

/* Ruby's GC calls this on every xmalloc and xfree to account for memory
   pressure, so it must not cost a lock.  The record of a live block only
   changes through operations on that block, which the caller serialises; the
   avail bit in `kind` may flip concurrently and is masked out. */
ZM_EXPORT size_t malloc_usable_size(void *p)
{
    if (!p) return 0;
    zm_chunk *c = zm_chunk_of(p);
    if (LIKELY((void *)c != p)) {
        if (UNLIKELY(!H.init) || c->hdr.magic != ZM_MAGIC) return 0;
        unsigned i = zm_page_idx(c, p);
        const zm_page *pg = &c->pages[i];
        switch (__atomic_load_n(&pg->kind, __ATOMIC_RELAXED) & 0x7f) {
        case PG_SRUN_CONT: pg = &c->pages[i - pg->len]; /* fall through */
        case PG_SRUN:      return zm_bins[pg->bin].size;
        case PG_LRUN:      return (size_t)pg->len * ZM_PAGE_SIZE;
        default:           return 0;
        }
    }
    zm_lock();                      /* huge: the list may change under us */
    size_t s = H.init ? zm_usable_locked(p) : 0;
    zm_unlock();
    return s;
}

/* Request-end hook: drop every dirty page and every empty chunk. */
ZM_EXPORT int malloc_trim(size_t pad)
{
    (void)pad;
    zm_lock();
    if (H.init) {
        if (H.madv) {
            zm_purge_empty_chunks(0);
            zm_purge_pass(0, 1);
        }
        H.purge_next = H.retain_pages;
        zm_chunk *c = H.chunks;
        while (c) {
            zm_chunk *next = c->hdr.next;
            if (c->hdr.free_pages == ZM_USABLE_PAGES) zm_chunk_unmap(c);
            c = next;
        }
    }
    zm_unlock();
    return 1;
}

#ifdef ZMALLOC_REQUEST_HEAP
/* Free every block of the heap at once.  Chunks stay mapped with their pages
   resident for the next request (no faults, no syscalls) as many as requests
   use at their peak, on average: ZendMM's rule, avg = (avg + peak) / 2, so
   after one large request the extra chunks go within a few requests.
   ZMALLOC_HEAP_KEEP_KB caps what is kept: later chunks are unmapped and
   resident pages over the cap are purged.  Huge blocks are always unmapped.
   Costs one pass over the page records of each kept chunk, whatever the
   number of blocks. */
ZM_EXPORT void zmalloc_heap_reset(void)
{
    zm_lock();
    if (!H.init) { zm_unlock(); return; }
    for (struct zm_huge *h = H.huge; h; h = h->next)   /* records live in chunks: read before wiping */
        munmap(h->ptr, h->size);
    H.huge = NULL;
    memset(H.avail, 0, sizeof H.avail);

    H.avg_chunks = (H.avg_chunks + (double)H.req_peak) / 2.0;
    unsigned keep_chunks = (unsigned)(H.avg_chunks + 0.1);
    if (H.keep_pages) {
        unsigned cap = (unsigned)((H.keep_pages + ZM_USABLE_PAGES - 1) / ZM_USABLE_PAGES);
        if (keep_chunks > cap) keep_chunks = cap;
    }
    if (!keep_chunks) keep_chunks = 1;
    zm_chunk *c = H.chunks;
    H.chunks = H.chunks_tail = H.achunks = H.achunks_tail = NULL;
    H.chunks_count = H.empty_chunks = 0;
    H.dirty_pages = 0;
    const uint64_t hdr = (1ull << ZM_HDR_PAGES) - 1;
    while (c) {
        zm_chunk *next = c->hdr.next;
        if (H.chunks_count >= keep_chunks) {
            ST_INC(chunks_unmapped);
            munmap(c, ZM_CHUNK_SIZE);
            c = next;
            continue;
        }
        unsigned dirty = 0;
        for (unsigned w = 0; w < ZM_PAGES / 64; w++) {
            uint64_t d = c->hdr.dirty_map[w] | c->hdr.used_map[w];   /* every touched page is resident */
            if (w == 0) d &= ~hdr;
            c->hdr.dirty_map[w] = d;
            c->hdr.used_map[w] = w == 0 ? hdr : 0;
            dirty += (unsigned)__builtin_popcountll(d);
        }
        memset(c->pages + ZM_HDR_PAGES, 0, (ZM_PAGES - ZM_HDR_PAGES) * sizeof(zm_page));
        c->hdr.free_pages = ZM_USABLE_PAGES;
        c->hdr.dirty_pages = dirty;
        c->hdr.flags = CH_EMPTY_COUNTED;
        c->hdr.next = NULL;
        c->hdr.prev = H.chunks_tail;
        if (H.chunks_tail) H.chunks_tail->hdr.next = c; else H.chunks = c;
        H.chunks_tail = c;
        zm_avail_add(c);
        H.chunks_count++;
        H.empty_chunks++;
        H.dirty_pages += dirty;
        c = next;
    }
    if (H.madv && H.keep_pages && H.dirty_pages > H.keep_pages) {
        zm_purge_empty_chunks(H.keep_pages);
        zm_purge_pass(H.keep_pages, 1);
    }
    /* the kept chunks must survive emptying during the next request */
    H.cache_chunks = keep_chunks > H.cache_env ? keep_chunks : H.cache_env;
    H.req_peak = 0;
    H.purge_next = H.retain_pages;
    zm_unlock();
}
#endif
