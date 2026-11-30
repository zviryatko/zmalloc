/*
 * The request heap (zmalloc.h): blocks of every tier, reset, reuse.
 *
 *   - blocks from the heap and from malloc do not overlap and keep their data;
 *   - after zmalloc_heap_reset() the heap hands out memory again and malloc's
 *     blocks are untouched;
 *   - without a cap the reset keeps what requests use on average: 300
 *     request-like cycles do not grow RSS, and after smaller requests the
 *     extra memory goes;
 *   - with ZMALLOC_HEAP_KEEP_KB the reset keeps about the cap, with
 *     ZMALLOC_MADV=free too, and calloc still returns zeros;
 *   - free() of a heap block aborts (the chunk magic differs).
 *
 * Runs only on zmalloc (the functions are weak references); passes elsewhere.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <sys/wait.h>
#include "test.h"

/* weak references bind when zmalloc is linked in; when it is preloaded, dlsym finds it */
extern void *zmalloc_heap_malloc(size_t) __attribute__((weak));
extern void *zmalloc_heap_calloc(size_t, size_t) __attribute__((weak));
extern void *zmalloc_heap_realloc(void *, size_t) __attribute__((weak));
extern void zmalloc_heap_free(void *) __attribute__((weak));
extern size_t zmalloc_heap_usable_size(void *) __attribute__((weak));
extern void zmalloc_heap_reset(void) __attribute__((weak));
static void *(*h_malloc)(size_t);
static void *(*h_calloc)(size_t, size_t);
static void *(*h_realloc)(void *, size_t);
static void (*h_free)(void *);
static size_t (*h_usable)(void *);
static void (*h_reset)(void);
#define SYM(v, name) (v = zmalloc_heap_##name ? zmalloc_heap_##name : (__typeof__(v))dlsym(RTLD_DEFAULT, "zmalloc_heap_" #name))

static const size_t sizes[] = { 1, 16, 24, 100, 1000, 3000, 4097, 14000, 20000, 300000, 3u << 20 };
#define NS (sizeof sizes / sizeof sizes[0])

/* one "request": allocate, write, free about half, grow some with realloc */
static size_t request(unsigned seed, int check, int N)
{
    enum { NMAX = 20000 };
    static unsigned char *p[NMAX];
    static size_t sz[NMAX];
    size_t total = 0;
    for (int i = 0; i < N; i++) {
        size_t s = sizes[(seed + i * 7) % (i % 100 ? 6 : NS)];
        p[i] = h_malloc(s);
        if (!p[i]) return 0;
        sz[i] = s;
        memset(p[i], (unsigned char)(i + seed), s);
        total += s;
    }
    for (int i = 0; i < N; i += 2) { h_free(p[i]); p[i] = NULL; }
    for (int i = 1; i < N; i += 10) {
        p[i] = h_realloc(p[i], sz[i] * 3 + 1);
        if (!p[i]) return 0;
        memset(p[i] + sz[i], (unsigned char)(i + seed), sz[i] * 2 + 1);
        sz[i] = sz[i] * 3 + 1;
    }
    if (check) {
        int bad = 0;
        for (int i = 1; i < N; i += 2)
            for (size_t k = 0; k < sz[i]; k += 97)
                if (p[i][k] != (unsigned char)(i + seed)) { bad++; break; }
        CHECK(bad == 0, "%d heap blocks lost their data", bad);
        for (int i = 1; i < N; i += 2)
            if (h_usable(p[i]) < sz[i]) { bad++; break; }
        CHECK(bad == 0, "usable size below the request");
    }
    return total;
}

/* a large calloc (whole pages, the path that may skip the memset) after resets */
static int calloc_zero(void)
{
    for (int r = 0; r < 3; r++) {
        unsigned char *q = h_malloc(300000);
        memset(q, 0xa5, 300000);
        h_reset();
    }
    unsigned char *z = h_calloc(1, 300000);
    int zero = z != NULL;
    for (int k = 0; zero && k < 300000; k++) if (z[k]) zero = 0;
    h_reset();
    return zero;
}

/* run fn in a child with the heap set up by env (the heap reads it at its first use) */
static int in_child(const char *keep, const char *madv, void (*fn)(void))
{
    pid_t pid = fork();
    if (pid == 0) {
        if (keep) setenv("ZMALLOC_HEAP_KEEP_KB", keep, 1);
        if (madv) setenv("ZMALLOC_MADV", madv, 1);
        fn();
        _exit(t_fail ? 1 : 0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static void capped(void)
{
    long base = t_rss_kb();
    for (unsigned r = 1; r <= 50; r++) {
        if (!request(r, r % 10 == 0, 20000)) { CHECK(0, "heap allocation failed in request %u", r); break; }
        h_reset();
    }
    long after = t_rss_kb();
    fprintf(stderr, "  cap 4 MB: %ld kB above start after 50 requests\n", after - base);
    CHECK(after - base < 8 * 1024, "RSS %ld kB above start with a 4 MB cap", after - base);
    CHECK(calloc_zero(), "calloc from a reused heap is not zero (cap)");
}

static void capped_lazy(void)
{
    for (unsigned r = 1; r <= 50; r++) {
        if (!request(r, r % 10 == 0, 20000)) { CHECK(0, "heap allocation failed in request %u", r); break; }
        h_reset();
    }
    CHECK(calloc_zero(), "calloc from a reused heap is not zero (MADV_FREE)");
}

int main(void)
{
    SYM(h_malloc, malloc); SYM(h_calloc, calloc); SYM(h_realloc, realloc);
    SYM(h_free, free); SYM(h_usable, usable_size); SYM(h_reset, reset);
    if (!t_on_zmalloc() || !h_reset) {
        fprintf(stderr, "  not on zmalloc: skipped\n");
        T_END("heap");
    }
    /* malloc's own blocks, to check they survive the resets */
    enum { M = 2000 };
    static unsigned char *m[M];
    for (int i = 0; i < M; i++) { m[i] = malloc(64 + i); memset(m[i], 0x5a, 64 + i); }

    CHECK(in_child("4096", NULL, capped), "capped heap (see above)");
    CHECK(in_child("4096", "free", capped_lazy), "capped heap with MADV_FREE (see above)");

    long base = t_rss_kb();
    CHECK(request(1, 1, 20000) > 0, "heap allocation failed");
    long peak = t_rss_kb();
    h_reset();
    CHECK(peak - base > 20 * 1024, "the heap did not grow RSS (%ld -> %ld kB)", base, peak);

    long mid = 0;
    for (unsigned r = 2; r < 300; r++) {
        if (!request(r, r % 50 == 0, 20000)) { CHECK(0, "heap allocation failed in request %u", r); break; }
        h_reset();
        if (r == 50) mid = t_rss_kb();
    }
    long end = t_rss_kb();
    fprintf(stderr, "  start %ld kB, first peak %ld kB, after 50 requests %ld kB, after 300 %ld kB\n",
            base, peak, mid, end);
    CHECK(end - base > 8 * 1024, "the reset kept only %ld kB for requests of %ld kB", end - base, peak - base);
    CHECK(end - mid < 4 * 1024, "RSS grew by %ld kB from request 50 to 300", end - mid);

    for (unsigned r = 0; r < 20; r++) { request(r, 0, 1000); h_reset(); }
    long small = t_rss_kb();
    fprintf(stderr, "  after 20 small requests: %ld kB\n", small);
    CHECK(end - small > 8 * 1024, "the kept memory did not shrink after small requests (%ld kB)", small);
    CHECK(calloc_zero(), "calloc from a reused heap is not zero");

    int bad = 0;
    for (int i = 0; i < M; i++) {
        for (int k = 0; k < 64 + i; k++) if (m[i][k] != 0x5a) { bad++; break; }
        free(m[i]);
    }
    CHECK(bad == 0, "%d malloc blocks changed across heap resets", bad);

    pid_t pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) { dup2(fd, 2); close(fd); }
        free(h_malloc(100));
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT, "free() of a heap block did not abort");
    T_END("heap");
}
