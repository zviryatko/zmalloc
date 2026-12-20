/*
 * Behaviour added for issue #3 (zmalloc-specific, skipped on other allocators):
 *
 *   - free() of a pointer zmalloc never handed out (stack, static, a foreign
 *     mmap, an address in no mapping) does not crash with SIGSEGV: release
 *     builds ignore it, the debug build aborts; malloc_usable_size gives 0;
 *   - free() of an interior pointer into a small slot aborts;
 *   - a corrupted free-list link aborts on the next malloc instead of handing
 *     out an arbitrary address;
 *   - malloc from a signal handler that interrupted malloc aborts with a
 *     message instead of deadlocking;
 *   - many huge blocks freed in any order; malloc_trim says whether it
 *     released anything; the glibc extras exist and behave.
 */
#include <errno.h>
#include <malloc.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include "test.h"

/* musl declares none of these; weak, so a missing one is NULL */
struct zm_t_mallinfo2 { size_t arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost; };
extern int malloc_trim(size_t) __attribute__((weak));
extern struct zm_t_mallinfo2 zm_t_mallinfo2(void) __asm__("mallinfo2") __attribute__((weak));
extern void *zm_t_pvalloc(size_t) __asm__("pvalloc") __attribute__((weak));
extern void *zm_t_reallocarray(void *, size_t, size_t) __asm__("reallocarray") __attribute__((weak));
extern void *zm_t_valloc(size_t) __asm__("valloc") __attribute__((weak));

static void quiet_child(void)
{
    struct rlimit no_core = { 0, 0 };
    setrlimit(RLIMIT_CORE, &no_core);
    int fd = open("/dev/null", O_WRONLY);
    if (fd >= 0) { dup2(fd, 2); close(fd); }
}

/* runs fn() in a child, killed after `secs`: the signal that ended it, 0 for
   a normal exit, -2 for a hang */
static int run_child(void (*fn)(void), int secs)
{
    pid_t pid = fork();
    if (pid == 0) {
        quiet_child();
        alarm((unsigned)secs);   /* default action of SIGALRM kills a hung child */
        fn();
        _exit(0);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return -1;
    if (WIFSIGNALED(status)) return WTERMSIG(status) == SIGALRM ? -2 : WTERMSIG(status);
    return 0;
}

static void *volatile keep[8];
static int on_stack_target;

static void free_stack(void)     { int x; keep[0] = &x; free(keep[0]); }
static void free_static(void)    { keep[0] = &on_stack_target; free(keep[0]); }
static void free_unmapped(void)  { keep[0] = (void *)(uintptr_t)0x10000000000ull; free(keep[0]); }
static void free_foreign_mmap(void)
{
    /* a 2 MB aligned foreign mapping: the old code took it for a huge block */
    char *m = mmap(NULL, 4u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) _exit(0);
    char *a = (char *)(((uintptr_t)m + (2u << 20) - 1) & ~(uintptr_t)((2u << 20) - 1));
    keep[0] = a;
    keep[1] = a + 4096;
    free(keep[0]);
    free(keep[1]);
}
static void free_interior(void)
{
    char *volatile p = malloc(64);
    keep[1] = malloc(64);   /* keep the run alive */
    keep[0] = p + 16;
    free(keep[0]);
}
static void corrupt_link(void)
{
    keep[4] = malloc(48);
    keep[5] = malloc(48);
    keep[1] = malloc(48);
    free(keep[4]);
    free(keep[5]);                           /* b -> a */
    *(void *volatile *)keep[5] = (void *)(uintptr_t)0x4141414141414141ull;   /* write after free over b's link */
    keep[2] = malloc(48);                    /* pops b */
    keep[3] = malloc(48);                    /* would follow the forged link */
}

static void on_alarm(int sig)
{
    (void)sig;
    void *volatile p = malloc(100);
    free(p);
}
static void signal_reentry(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;
    sigaction(SIGPROF, &sa, NULL);
    struct itimerval it = { { 0, 50 }, { 0, 50 } };
    setitimer(ITIMER_PROF, &it, NULL);
    for (;;) {   /* keep[] is volatile: the compiler may not drop the malloc/free pairs */
        for (int i = 0; i < 8; i++) keep[i] = malloc((size_t)(i + 1) * 24);
        for (int i = 0; i < 8; i++) free(keep[i]);
    }
}

int main(void)
{
    if (!t_on_zmalloc()) {
        fprintf(stderr, "hardening: not on zmalloc, skipped\n");
        T_END("hardening");
    }
    int r;

    /* foreign pointers: ignored (release) or SIGABRT (debug), never a crash */
    r = run_child(free_stack, 10);        CHECK(r == 0 || r == SIGABRT, "free(stack pointer): signal %d", r);
    r = run_child(free_static, 10);       CHECK(r == 0 || r == SIGABRT, "free(static pointer): signal %d", r);
    r = run_child(free_unmapped, 10);     CHECK(r == 0 || r == SIGABRT, "free(unmapped address): signal %d", r);
    r = run_child(free_foreign_mmap, 10); CHECK(r == 0 || r == SIGABRT, "free(foreign 2 MB aligned mapping): signal %d", r);
    int x;
    CHECK(malloc_usable_size(&x) == 0, "malloc_usable_size(stack pointer) != 0");
    CHECK(malloc_usable_size((void *)(uintptr_t)0x10000000000ull) == 0, "malloc_usable_size(unmapped) != 0");

    /* bad frees of our own blocks */
    r = run_child(free_interior, 10);     CHECK(r == SIGABRT, "free(interior pointer): signal %d, want SIGABRT", r);
    r = run_child(corrupt_link, 10);      CHECK(r == SIGABRT, "corrupted free list: signal %d, want SIGABRT", r);

    /* re-entry from a signal handler: abort, not a hang */
    r = run_child(signal_reentry, 20);    CHECK(r == SIGABRT, "malloc in a signal handler: %s %d", r == -2 ? "hung," : "signal", r);

    /* many huge blocks, freed out of order */
    enum { NH = 300 };
    static void *huge[NH];
    for (int i = 0; i < NH; i++) {
        huge[i] = malloc((size_t)(3 + i % 3) << 20);
        CHECK(huge[i] != NULL, "huge malloc %d failed", i);
        if (huge[i]) { ((char *)huge[i])[0] = 1; CHECK(malloc_usable_size(huge[i]) >= (size_t)(3 + i % 3) << 20, "huge usable size"); }
    }
    if (zm_t_mallinfo2) CHECK(zm_t_mallinfo2().hblks >= NH, "mallinfo2().hblks %zu < %d", zm_t_mallinfo2().hblks, NH);
    for (int i = 0; i < NH; i += 2) free(huge[i]);
    for (int i = NH - 1; i >= 0; i -= 2) huge[i] = realloc(huge[i], 9u << 20);
    for (int i = 1; i < NH; i += 2) { CHECK(huge[i] && ((char *)huge[i])[0] == 1, "huge realloc lost data"); free(huge[i]); }

    /* malloc_trim: 1 when something went back, then 0 */
    CHECK(malloc_trim != NULL, "malloc_trim not exported");
    if (malloc_trim) {
        void *b[64];
        for (int i = 0; i < 64; i++) { b[i] = malloc(65536); memset(b[i], 1, 65536); }
        for (int i = 0; i < 64; i++) free(b[i]);
        CHECK(malloc_trim(0) == 1, "malloc_trim after freeing 4 MB returned 0");
        CHECK(malloc_trim(0) == 0, "second malloc_trim returned 1");
    }

    /* glibc extras */
    CHECK(zm_t_reallocarray != NULL && zm_t_valloc != NULL && zm_t_pvalloc != NULL && zm_t_mallinfo2 != NULL,
          "reallocarray/valloc/pvalloc/mallinfo2 not exported");
    if (zm_t_reallocarray) {
        errno = 0;
        CHECK(zm_t_reallocarray(NULL, SIZE_MAX / 2, 3) == NULL && errno == ENOMEM, "reallocarray overflow not ENOMEM");
        void *q = zm_t_reallocarray(NULL, 10, 10);
        CHECK(q && malloc_usable_size(q) >= 100, "reallocarray(NULL, 10, 10)");
        free(q);
    }
    if (zm_t_valloc) { void *q = zm_t_valloc(100); CHECK(q && !((uintptr_t)q & 4095), "valloc not page aligned"); free(q); }
    if (zm_t_pvalloc) { void *q = zm_t_pvalloc(5000); CHECK(q && !((uintptr_t)q & 4095) && malloc_usable_size(q) >= 8192, "pvalloc"); free(q); }

    /* realloc(p, 0): glibc frees and returns NULL, musl returns a block */
    void *z = realloc(malloc(10), 0);
#ifdef __GLIBC__
    CHECK(z == NULL, "realloc(p, 0) on glibc returned a block");
#else
    CHECK(z != NULL, "realloc(p, 0) on musl returned NULL");
#endif
    free(z);

    T_END("hardening");
}
