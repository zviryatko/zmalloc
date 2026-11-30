/*
 * The request heap (zmalloc.h): blocks of every tier, reset, reuse.
 *
 *   - blocks from the heap and from malloc do not overlap and keep their data;
 *   - after zmalloc_heap_reset() the heap hands out memory again, malloc's
 *     blocks are untouched, and RSS falls to about the keep cap;
 *   - 300 request-like cycles of allocate + reset do not grow RSS;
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
static size_t request(unsigned seed, int check)
{
    enum { N = 20000 };
    static unsigned char *p[N];
    static size_t sz[N];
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

    long base = t_rss_kb();
    CHECK(request(1, 1) > 0, "heap allocation failed");
    long peak = t_rss_kb();
    h_reset();
    long after = t_rss_kb();
    fprintf(stderr, "  first request: base %ld kB, peak %ld kB, after reset %ld kB\n", base, peak, after);
    CHECK(peak - base > 20 * 1024, "the heap did not grow RSS (%ld -> %ld kB)", base, peak);
    CHECK(after - base < 8 * 1024, "RSS after reset still %ld kB above start", after - base);

    for (unsigned r = 2; r < 300; r++) {
        if (!request(r, r % 50 == 0)) { CHECK(0, "heap allocation failed in request %u", r); break; }
        h_reset();
    }
    long end = t_rss_kb();
    fprintf(stderr, "  after 300 requests: %ld kB\n", end);
    CHECK(end - base < 8 * 1024, "RSS grew by %ld kB over 300 requests", end - base);

    void *z = h_calloc(1000, 10);
    int zero = 1;
    for (int k = 0; k < 10000; k++) if (((unsigned char *)z)[k]) { zero = 0; break; }
    CHECK(z && zero, "calloc from a reused heap is not zero");
    h_reset();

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
