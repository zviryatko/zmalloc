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
 * not take the lock for chunk blocks.  Like every lock-based malloc it is
 * not async-signal-safe: a signal handler that allocates while its thread
 * is inside malloc aborts with a message instead of deadlocking.
 *
 * Which pointers are ours: every chunk and huge block is registered in a
 * two-level radix map at 2 MB granularity, so free() never reads memory at
 * a foreign address.  A pointer that is not ours is ignored by free() (a
 * glibc LD_PRELOAD process can hand back blocks from ld.so's start-up
 * allocator) and aborts realloc(); the debug build aborts on both.
 *
 * Hardening: free-list links are XOR-mangled with a per-process secret and
 * the slot address (safe-linking) and checked to stay inside their run;
 * free() checks that a small pointer is the start of a handed-out slot.
 *
 * Build:  cc -O2 -shared -fPIC -fvisibility=hidden -o libzmalloc.so zmalloc.c
 *         -DZMALLOC_STATS : keep counters, print them at exit when ZMALLOC_STATS=1
 *                           (also exports zm_dump_stats() and zm_resident_kb() for probes)
 *         -DZMALLOC_DEBUG : poison freed memory, check free list membership
 * Env:    ZMALLOC_RETAIN_KB (16384, max 64 GB), ZMALLOC_CACHE_CHUNKS (1, max 4096),
 *         ZMALLOC_MADV (dontneed|free|none), ZMALLOC_STATS (0|1),
 *         ZMALLOC_THP (0|1: madvise(MADV_HUGEPAGE) on chunks; needs THP "madvise" or "always")
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>   /* struct mallinfo, mallinfo2 */
#endif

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
#define ZM_MAGIC        0x5a4d4d32u                                  /* "ZMM2" */
#define ZM_HUGE_BIN     1                                            /* 32 B bin for huge-block records */
#define ZM_PURGE_BATCH  64u                                          /* pages: smallest dirty growth between purges */

/* ---------------------------------------------------------------- bins */

struct zm_bin_info {
    uint16_t size;   /* object size */
    uint16_t pages;  /* pages per run */
    uint16_t count;  /* objects per run */
    uint16_t limit;  /* count * size: bump allocation stops here */
    uint32_t rcp;    /* ceil(2^32 / size): off / size == (off * rcp) >> 32 for every off in a run */
};

#define B(sz, pg) { sz, pg, (pg * 4096) / sz, ((pg * 4096) / sz) * sz, (uint32_t)(((1ull << 32) + sz - 1) / sz) }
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
    struct zm_huge *next, *prev;   /* all huge blocks, for statistics and mallinfo */
};
_Static_assert(sizeof(struct zm_huge) <= 32, "huge record must fit the 32 B bin");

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
    uintptr_t key;             /* second word of a freed small slot (xor its address): a double free check */
    uintptr_t secret;          /* free-list link mangling */
    uintptr_t map_hint;        /* where the next chunk mapping is likely to land 2 MB aligned */
    size_t    retain_pages;
    size_t    purge_next;      /* do not try purging again before dirty_pages reaches this */
    unsigned  cache_chunks;
    unsigned  chunks_count;
    unsigned  empty_chunks;
    unsigned  huge_count;
    size_t    huge_bytes;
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

static void zm_fatal(const char *msg);

/* The lock word holds the owner's thread id, so a thread that finds the lock
   taken by itself (a signal handler that interrupted malloc and calls malloc
   again) aborts with a message instead of spinning forever. */
static uintptr_t zm_lk;

static inline uintptr_t zm_self(void)
{
    return (uintptr_t)pthread_self();
}

static void zm_lock_slow(uintptr_t self)
{
    if (__atomic_load_n(&zm_lk, __ATOMIC_RELAXED) == self)
        zm_fatal("malloc re-entered by the thread that holds its lock (allocating in a signal handler?)");
    for (int spins = 0;; spins++) {
        uintptr_t z = 0;
        if (!__atomic_load_n(&zm_lk, __ATOMIC_RELAXED) &&
            __atomic_compare_exchange_n(&zm_lk, &z, self, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return;
        if (spins >= 64) {
            sched_yield();
            spins = 0;
        }
    }
}

static inline void zm_lock(void)
{
    uintptr_t self = zm_self(), z = 0;
    if (LIKELY(__atomic_compare_exchange_n(&zm_lk, &z, self, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)))
        return;
    zm_lock_slow(self);
}

static inline void zm_unlock(void)
{
    __atomic_store_n(&zm_lk, 0, __ATOMIC_RELEASE);
}

/* ---------------------------------------------------------------- misc */

static void zm_fatal(const char *msg)
{
    (void)!write(2, "zmalloc: ", 9);
    (void)!write(2, msg, strlen(msg));
    (void)!write(2, "\n", 1);
    abort();
}

/* getenv and strtol without libc: init runs inside the first malloc, which
   may come from anywhere (a constructor, ld.so, a signal handler) */
extern char **environ;

static const char *zm_getenv(const char *name)
{
    size_t n = strlen(name);
    char **e = environ;
    if (!e) return NULL;
    for (; *e; e++)
        if (!strncmp(*e, name, n) && (*e)[n] == '=') return *e + n + 1;
    return NULL;
}

/* a decimal integer clamped to [lo, hi]; def when unset or not a number */
static long zm_env_long(const char *name, long def, long lo, long hi)
{
    const char *v = zm_getenv(name);
    if (!v || !*v) return def;
    int neg = *v == '-';
    if (*v == '-' || *v == '+') v++;
    if (!*v) return def;
    long r = 0;
    for (; *v; v++) {
        if (*v < '0' || *v > '9') return def;
        if (r < hi) r = r * 10 + (*v - '0');   /* saturates: hi is far below LONG_MAX / 10 */
    }
    if (neg) r = -r;
    return r < lo ? lo : r > hi ? hi : r;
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

/* ---------------------------------------------------------------- address map */

/* One entry per 2 MB of address space: 0 = not ours, ZM_MAP_CHUNK = a chunk,
   anything else = the record of a huge block that starts there.  Leaves are
   mapped on demand and never freed, so lookups need no lock. */
#if UINTPTR_MAX > 0xffffffffu
#define ZM_VA_BITS 48
#else
#define ZM_VA_BITS 32
#endif
#define ZM_GRAN_SHIFT  21
#define ZM_LEAF_BITS   13                                    /* 8192 entries: 16 GB per leaf */
#define ZM_GRAN_BITS   (ZM_VA_BITS - ZM_GRAN_SHIFT)
#define ZM_TOP_BITS    (ZM_GRAN_BITS > ZM_LEAF_BITS ? ZM_GRAN_BITS - ZM_LEAF_BITS : 0)
#define ZM_MAP_CHUNK   ((uintptr_t)1)

static uintptr_t *zm_map[(size_t)1 << ZM_TOP_BITS];

static inline uintptr_t zm_map_get(const void *p)
{
    uintptr_t a = (uintptr_t)p;
#if ZM_VA_BITS < 64 && UINTPTR_MAX > 0xffffffffu
    if (a >> ZM_VA_BITS) return 0;
#endif
    uintptr_t g = a >> ZM_GRAN_SHIFT;
    uintptr_t *leaf = __atomic_load_n(&zm_map[g >> ZM_LEAF_BITS], __ATOMIC_ACQUIRE);
    if (!leaf) return 0;
    return __atomic_load_n(&leaf[g & ((1u << ZM_LEAF_BITS) - 1)], __ATOMIC_ACQUIRE);
}

static void *zm_mmap(size_t size);

/* under the lock; 0 when the leaf could not be mapped */
static int zm_map_set(const void *p, uintptr_t v)
{
    uintptr_t a = (uintptr_t)p;
#if ZM_VA_BITS < 64 && UINTPTR_MAX > 0xffffffffu
    if (a >> ZM_VA_BITS) return 0;   /* outside the map: never handed out */
#endif
    uintptr_t g = a >> ZM_GRAN_SHIFT;
    uintptr_t **slot = &zm_map[g >> ZM_LEAF_BITS];
    uintptr_t *leaf = *slot;
    if (!leaf) {
        if (!v) return 1;
        leaf = zm_mmap(sizeof(uintptr_t) << ZM_LEAF_BITS);
        if (!leaf) return 0;
        __atomic_store_n(slot, leaf, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&leaf[g & ((1u << ZM_LEAF_BITS) - 1)], v, __ATOMIC_RELEASE);
    return 1;
}

/* ---------------------------------------------------------------- mmap */

static void *zm_mmap(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

/* size is a page multiple, align a power of two >= page size.  The kernel
   hands out mappings top-down, so the range just below the previous aligned
   mapping is usually free and aligned: one mmap.  Otherwise over-map by the
   alignment and trim, instead of first trying a plain mmap that is almost
   never aligned. */
static void *zm_mmap_aligned(size_t size, size_t align)
{
    void *p;
    uintptr_t hint = H.map_hint;
    if (hint && !(hint & (align - 1))) {
        p = mmap((void *)hint, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            if (p == (void *)hint) goto done;
            munmap(p, size);
        }
    }
    p = zm_mmap(size + align);
    if (!p) return NULL;
    {
        uintptr_t a = ((uintptr_t)p + align - 1) & ~(uintptr_t)(align - 1);
        size_t head = a - (uintptr_t)p;
        size_t tail = align - head;
        if (head) munmap(p, head);
        if (tail) munmap((char *)a + size, tail);
        p = (void *)a;
    }
done:
    H.map_hint = (uintptr_t)p > size ? (uintptr_t)p - size : 0;
    return p;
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
    if (UNLIKELY(!zm_map_set(c, ZM_MAP_CHUNK))) {
        munmap(c, ZM_CHUNK_SIZE);
        return NULL;
    }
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
    zm_map_set(c, 0);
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
   so a range the kernel refused must stay dirty.
     - EINVAL for MADV_FREE (a kernel before 4.5): fall back to MADV_DONTNEED;
     - EINVAL for MADV_DONTNEED (locked memory, say): it will never work, stop;
     - anything else (EAGAIN, ENOMEM) is transient: this range stays dirty and
       the next purge, one batch later, tries again. */
static int zm_release(void *p, size_t len)
{
    if (!H.madv) return 0;   /* 0 is MADV_NORMAL, which releases nothing */
    int saved = errno;
    for (;;) {
        if (madvise(p, len, H.madv) == 0) return 1;
        int e = errno;
        errno = saved;   /* free() must not change errno */
        if (e == EINVAL && H.madv == MADV_FREE) {
            H.madv = MADV_DONTNEED;   /* H.lazy stays set: pages purged before may keep data */
            continue;
        }
        if (e == EINVAL) H.madv = 0;
        return 0;
    }
}

/* release dirty runs of at least minrun pages until at most target dirty pages remain */
static size_t zm_purge_pass(size_t target, unsigned minrun)
{
    size_t released = 0;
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
                released += n;
                ST_INC(madvise_calls);
                ST_ADD(madvise_pages, n);
            }
            i = j;
        }
    }
    return released;
}

/* release the whole body of every empty chunk that still has dirty pages: one call per chunk */
static size_t zm_purge_empty_chunks(size_t target)
{
    size_t released = 0;
    for (zm_chunk *c = H.chunks; c && H.madv && H.dirty_pages > target; c = c->hdr.next) {
        if (c->hdr.free_pages != ZM_USABLE_PAGES || !c->hdr.dirty_pages) continue;
        if (!zm_release(zm_page_addr(c, ZM_HDR_PAGES), (size_t)ZM_USABLE_PAGES * ZM_PAGE_SIZE))
            break;
        memset(c->hdr.dirty_map, 0, sizeof c->hdr.dirty_map);
        H.dirty_pages -= c->hdr.dirty_pages;
        released += c->hdr.dirty_pages;
        ST_INC(madvise_calls);
        ST_ADD(madvise_pages, c->hdr.dirty_pages);
        c->hdr.dirty_pages = 0;
    }
    return released;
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
    /* if the target was not reached, wait for half a cap more before scanning
       again; never less than a minimum batch, so a cap of 0 does not scan every
       chunk on every free */
    size_t step = H.retain_pages / 2 > ZM_PURGE_BATCH ? H.retain_pages / 2 : ZM_PURGE_BATCH;
    H.purge_next = H.dirty_pages > H.retain_pages ? H.dirty_pages + step
                 : H.retain_pages > ZM_PURGE_BATCH ? H.retain_pages : ZM_PURGE_BATCH;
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

/* Free-list links are stored mangled (safe-linking): an overflow into a freed
   slot, or a leaked slot's contents, do not give a usable pointer. */
static inline void *zm_link(const void *slot, const void *next)
{
    return (void *)((uintptr_t)next ^ ((uintptr_t)slot >> ZM_PAGE_SHIFT) ^ H.secret);
}
#define zm_next(slot) ((void *)zm_link((slot), *(void *const *)(slot)))

/* the double free marker of a slot: differs per slot */
static inline uintptr_t zm_marker(const void *slot)
{
    return H.key ^ (uintptr_t)slot;
}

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
        void *next = zm_next(p);
        if (next) {
            /* a link must point at a slot of the same run */
            char *run = zm_run_addr(pg);
            if (UNLIKELY((uintptr_t)next & 15 || (char *)next < run || (char *)next >= run + pg->bump))
                zm_fatal("malloc(): corrupted free list (write after free?)");
        }
        pg->free = next;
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
    const struct zm_bin_info *bi = &zm_bins[bin];
    /* A run with no live object (the bin's kept run) cannot hold p. */
    if (UNLIKELY(pg->used == 0)) zm_fatal("free(): double free");
    /* p must be the start of a slot that was handed out: an interior or
       stale pointer would put an overlapping slot on the free list */
    {
        uint32_t off = (uint32_t)((char *)p - (char *)zm_page_addr(c, idx));
        uint32_t q = (uint32_t)(((uint64_t)off * bi->rcp) >> 32);   /* off / size */
        if (UNLIKELY(q * bi->size != off || off >= pg->bump))
            zm_fatal("free(): pointer is not the start of an object");
    }
#ifdef ZMALLOC_DEBUG
    for (void *q = pg->free; q; q = zm_next(q))
        if (q == p) zm_fatal("free(): double free");
    memset(p, 0xdd, bi->size);
#endif
    /* A freed slot holds its marker in its second word.  A slot that holds it
       is a double free, or a live object whose data happens to match: the
       run's free list decides.  The walk is bounded, so a list broken by a
       write after free cannot loop. */
    if (UNLIKELY(((uintptr_t *)p)[1] == zm_marker(p))) {
        unsigned n = bi->count;
        for (void *q = pg->free; q && n; q = zm_next(q), n--)
            if (q == p) zm_fatal("free(): double free");
    }
    *(void **)p = zm_link(p, pg->free);
    ((uintptr_t *)p)[1] = zm_marker(p);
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
    __atomic_store_n(&pg->len, (uint16_t)n, __ATOMIC_RELAXED);   /* read by malloc_usable_size without the lock */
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
    __atomic_store_n(&c->pages[i].len, (uint16_t)n, __ATOMIC_RELAXED);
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
    if (UNLIKELY(!zm_map_set(p, (uintptr_t)h))) {
        munmap(p, map);
        zm_free_ptr(h);
        return NULL;
    }
    if (H.thp) madvise(p, map, MADV_HUGEPAGE);
    h->ptr = p;
    h->size = map;
    h->prev = NULL;
    h->next = H.huge;
    if (H.huge) H.huge->prev = h;
    H.huge = h;
    H.huge_count++;
    H.huge_bytes += map;
    ST_INC(huge_allocs);
    return p;
}

static void zm_free_huge(struct zm_huge *h)
{
    if (h->prev) h->prev->next = h->next; else H.huge = h->next;
    if (h->next) h->next->prev = h->prev;
    H.huge_count--;
    H.huge_bytes -= h->size;
    zm_map_set(h->ptr, 0);
    munmap(h->ptr, h->size);
    zm_free_ptr(h);
}

/* p is not a block of ours: see the comment at the top */
static void zm_foreign(const char *what)
{
#ifdef ZMALLOC_DEBUG
    zm_fatal(what);
#else
    (void)what;
#endif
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
    uintptr_t e = zm_map_get(c);
    if (UNLIKELY(e != ZM_MAP_CHUNK)) {
        if (!e) { zm_foreign("free(): pointer not from zmalloc"); return; }
        if ((void *)c != p) zm_fatal("free(): pointer inside a block");
        zm_free_huge((struct zm_huge *)e);
        return;
    }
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

static void *zm_realloc_locked(void *p, size_t size)
{
    zm_chunk *c = zm_chunk_of(p);
    size_t old;
    uintptr_t e = zm_map_get(c);

    if (UNLIKELY(e != ZM_MAP_CHUNK)) {
        /* its size is unknown, so it cannot be moved */
        if (!e) zm_fatal("realloc(): pointer not from zmalloc");
        if ((void *)c != p) zm_fatal("realloc(): pointer inside a block");
        struct zm_huge *h = (struct zm_huge *)e;
        old = h->size;
        if (size > ZM_MAX_LARGE) {
            size_t map = zm_huge_map_size(size);
            if (map == old) return p;
            if (map < old) {
                munmap((char *)p + map, old - map);
                H.huge_bytes -= old - map;
                h->size = map;
                ST_INC(realloc_inplace);
                return p;
            }
            /* grow: reserve an aligned range and move the pages there without copying */
            void *np = zm_mmap_aligned(map, ZM_CHUNK_SIZE);
            if (np && !zm_map_set(np, (uintptr_t)h)) {   /* register first: this can fail, mremap cannot be undone */
                munmap(np, map);
                np = NULL;
            }
            if (np) {
                void *r = mremap(p, old, map, MREMAP_MAYMOVE | MREMAP_FIXED, np);
                if (r == np) {
                    zm_map_set(p, 0);
                    h->ptr = np;
                    h->size = map;
                    H.huge_bytes += map - old;
                    if (H.thp) madvise(np, map, MADV_HUGEPAGE);   /* mremap keeps the flag on the moved part only */
                    ST_INC(realloc_inplace);
                    return np;
                }
                zm_map_set(np, 0);
                munmap(np, map);
            }
        }
        goto move;
    }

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
                __atomic_store_n(&pg->len, (uint16_t)n, __ATOMIC_RELAXED);   /* read by malloc_usable_size without the lock */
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
    /* clamped: 64 GB retained, 4096 cached chunks (8 GB); also keeps the
       page arithmetic from overflowing on 32-bit targets */
    long kb = zm_env_long("ZMALLOC_RETAIN_KB", 16384, 0, 64L << 20);
    H.retain_pages = (size_t)kb / (ZM_PAGE_SIZE / 1024);
    H.purge_next = H.retain_pages > ZM_PURGE_BATCH ? H.retain_pages : ZM_PURGE_BATCH;
    H.cache_chunks = (unsigned)zm_env_long("ZMALLOC_CACHE_CHUNKS", 1, 0, 4096);
    H.madv = MADV_DONTNEED;
    const char *m = zm_getenv("ZMALLOC_MADV");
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
    H.print_stats = zm_env_long("ZMALLOC_STATS", 0, 0, 1) != 0;
    H.thp = zm_env_long("ZMALLOC_THP", 0, 0, 1) != 0;
    /* the kernel's 16 random bytes (AT_RANDOM); address bits when missing */
    uintptr_t r0 = 0, r1 = 0;
    const unsigned char *rnd = (const unsigned char *)getauxval(AT_RANDOM);
    if (rnd) {
        memcpy(&r0, rnd, sizeof r0);
        memcpy(&r1, rnd + 8, sizeof r1);
    }
    r0 ^= ((uintptr_t)&H ^ (uintptr_t)0x7a6d616c6c6f63ull) * (uintptr_t)0x9e3779b97f4a7c15ull;
    r1 ^= ((uintptr_t)&r0 ^ (uintptr_t)zm_getenv) * (uintptr_t)0xbf58476d1ce4e5b9ull;
    H.secret = r0;
    H.key = r1 | 1;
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
    if (H.print_stats && !reported++) {
        zm_lock();   /* other threads may still allocate during exit() */
        zm_print_stats();
        zm_unlock();
    }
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
    if (LIKELY(H.init)) {          /* before the first malloc nothing is ours */
        ST_INC(free_calls);
        zm_free_ptr(p);
    } else {
        zm_foreign("free(): pointer not from zmalloc");
    }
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
#ifdef __GLIBC__
    /* glibc frees and returns NULL; musl, whose behaviour zmalloc keeps
       elsewhere, returns a minimal block like malloc(0) */
    if (!size) { free(p); return NULL; }
#endif
    if (UNLIKELY(size > (size_t)PTRDIFF_MAX)) { errno = ENOMEM; return NULL; }
    zm_lock();
    if (UNLIKELY(!H.init)) zm_fatal("realloc(): pointer not from zmalloc");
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
   pressure, so it must not cost a lock.  The address map says whether p is
   in a chunk without touching p's memory.  The record of a live block only
   changes through operations on that block, which the caller serialises
   (an in-place realloc rewrites `len`); the avail bit in `kind` may flip
   concurrently and is masked out.  The fields are read atomically, so a
   caller that races its own realloc gets the old or the new size, not a
   torn value. */
ZM_EXPORT size_t malloc_usable_size(void *p)
{
    if (!p) return 0;
    zm_chunk *c = zm_chunk_of(p);
    uintptr_t e = zm_map_get(c);
    if (LIKELY(e == ZM_MAP_CHUNK)) {
        unsigned i = zm_page_idx(c, p);
        const zm_page *pg = &c->pages[i];
        switch (__atomic_load_n(&pg->kind, __ATOMIC_RELAXED) & 0x7f) {
        case PG_SRUN_CONT: pg = &c->pages[i - __atomic_load_n(&pg->len, __ATOMIC_RELAXED)]; /* fall through */
        case PG_SRUN:      return zm_bins[__atomic_load_n(&pg->bin, __ATOMIC_RELAXED)].size;
        case PG_LRUN:      return (size_t)__atomic_load_n(&pg->len, __ATOMIC_RELAXED) * ZM_PAGE_SIZE;
        default:           return 0;
        }
    }
    if (!e || (void *)c != p) return 0;
    zm_lock();                      /* huge: the record could be freed under us */
    e = zm_map_get(c);
    size_t s = e && e != ZM_MAP_CHUNK ? ((struct zm_huge *)e)->size : 0;
    zm_unlock();
    return s;
}

/* Request-end hook: drop every dirty page and every empty chunk.  Returns 1
   when memory went back to the kernel, 0 when there was nothing to release. */
ZM_EXPORT int malloc_trim(size_t pad)
{
    (void)pad;
    size_t released = 0;
    zm_lock();
    if (H.init) {
        if (H.madv) {
            released += zm_purge_empty_chunks(0);
            released += zm_purge_pass(0, 1);
        }
        H.purge_next = H.retain_pages > ZM_PURGE_BATCH ? H.retain_pages : ZM_PURGE_BATCH;
        zm_chunk *c = H.chunks;
        while (c) {
            zm_chunk *next = c->hdr.next;
            if (c->hdr.free_pages == ZM_USABLE_PAGES) {
                zm_chunk_unmap(c);
                released++;
            }
            c = next;
        }
    }
    zm_unlock();
    return released != 0;
}

/* ---------------------------------------------------------------- glibc extras */

ZM_EXPORT void *reallocarray(void *p, size_t n, size_t m)
{
    if (n && m > SIZE_MAX / n) { errno = ENOMEM; return NULL; }
    return realloc(p, n * m);
}

ZM_EXPORT void *valloc(size_t size)
{
    return aligned_alloc(ZM_PAGE_SIZE, size);
}

ZM_EXPORT void *pvalloc(size_t size)
{
    size_t r = (size + ZM_PAGE_SIZE - 1) & ~(ZM_PAGE_SIZE - 1);
    if (r < size) { errno = ENOMEM; return NULL; }
    return aligned_alloc(ZM_PAGE_SIZE, r ? r : ZM_PAGE_SIZE);
}

/* no tunables through mallopt: 0 is "not done" */
ZM_EXPORT int mallopt(int param, int value)
{
    (void)param; (void)value;
    return 0;
}

#ifndef __GLIBC__
struct mallinfo  { int arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost; };
struct mallinfo2 { size_t arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost; };
#endif

/* page-granular: a small run counts as used in full */
ZM_EXPORT struct mallinfo2 mallinfo2(void)
{
    struct mallinfo2 mi;
    memset(&mi, 0, sizeof mi);
    zm_lock();
    size_t free_pages = 0;
    for (zm_chunk *c = H.chunks; c; c = c->hdr.next) free_pages += c->hdr.free_pages;
    mi.arena    = (size_t)H.chunks_count * ZM_CHUNK_SIZE;          /* bytes in chunks */
    mi.ordblks  = H.chunks_count;
    mi.hblks    = H.huge_count;                                    /* huge mappings */
    mi.hblkhd   = H.huge_bytes;
    mi.uordblks = ((size_t)H.chunks_count * ZM_USABLE_PAGES - free_pages) * ZM_PAGE_SIZE;
    mi.fordblks = free_pages * ZM_PAGE_SIZE;
    mi.keepcost = H.dirty_pages * ZM_PAGE_SIZE;                     /* freed, still resident */
    zm_unlock();
    return mi;
}

ZM_EXPORT struct mallinfo mallinfo(void)
{
    struct mallinfo2 m2 = mallinfo2();
    struct mallinfo mi;
#define CL(x) ((x) > (size_t)0x7fffffff ? 0x7fffffff : (int)(x))
    mi.arena = CL(m2.arena); mi.ordblks = CL(m2.ordblks); mi.smblks = 0;
    mi.hblks = CL(m2.hblks); mi.hblkhd = CL(m2.hblkhd); mi.usmblks = 0; mi.fsmblks = 0;
    mi.uordblks = CL(m2.uordblks); mi.fordblks = CL(m2.fordblks); mi.keepcost = CL(m2.keepcost);
#undef CL
    return mi;
}

ZM_EXPORT void malloc_stats(void)
{
#ifdef ZMALLOC_STATS
    zm_dump_stats();
#else
    struct mallinfo2 mi = mallinfo2();
    char buf[256];
    int n = snprintf(buf, sizeof buf,
                     "zmalloc: chunks %zu kB, in use %zu kB, free %zu kB (dirty %zu kB), huge %zu blocks %zu kB\n",
                     mi.arena / 1024, mi.uordblks / 1024, mi.fordblks / 1024, mi.keepcost / 1024,
                     mi.hblks, mi.hblkhd / 1024);
    if (n > 0) (void)!write(2, buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1);
#endif
}
