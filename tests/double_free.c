/*
 * Double free rules (zmalloc-specific; the C standard leaves a double free
 * undefined, musl's mallocng and glibc abort on it):
 *
 *   - a small block freed twice aborts, with other blocks of its run still
 *     live, alone in its run, and when it is not the last block freed;
 *   - a large block freed twice aborts;
 *   - a live block whose data matches a freed slot's marker frees normally.
 *
 * Each case runs in a child, so an abort is the expected result there.
 */
#include <signal.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include "test.h"

static void quiet_child(void)
{
    struct rlimit no_core = { 0, 0 };
    setrlimit(RLIMIT_CORE, &no_core);
    int fd = open("/dev/null", O_WRONLY);
    if (fd >= 0) { dup2(fd, 2); close(fd); }
}

/* runs fn() in a child: 1 when it was killed by SIGABRT, 0 when it exited */
static int aborts(void (*fn)(void))
{
    pid_t pid = fork();
    if (pid == 0) {
        quiet_child();
        fn();
        _exit(0);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return -1;
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

/* volatile, so that the compiler does not see the double free */
static void *volatile keep[4];

static void small_twice_others_live(void)
{
    for (int i = 0; i < 3; i++) keep[i] = malloc(40);
    free(keep[0]);
    free(keep[0]);
}

static void small_twice_alone(void)
{
    keep[0] = malloc(200);
    free(keep[0]);
    free(keep[0]);
}

static void small_twice_not_last(void)
{
    for (int i = 0; i < 3; i++) keep[i] = malloc(72);
    free(keep[0]);
    free(keep[1]);
    free(keep[0]);
}

static void large_twice(void)
{
    keep[0] = malloc(100000);
    free(keep[0]);
    free(keep[0]);
}

static void marker_in_live_data(void)
{
    /* Read the marker a freed slot holds, write it into a live block of the
       same run, and free that block: only a real double free may abort. */
    for (int i = 0; i < 3; i++) keep[i] = malloc(24);
    free(keep[0]);
    uintptr_t marker = ((volatile uintptr_t *)keep[0])[1];
    ((uintptr_t *)keep[1])[1] = marker;
    free(keep[1]);
    free(keep[2]);
}

int main(void)
{
    if (!t_on_zmalloc()) {
        fprintf(stderr, "double_free: not on zmalloc, skipped\n");
        T_END("double_free");
    }

    CHECK(aborts(small_twice_others_live) == 1, "small block freed twice, others live: no abort");
    CHECK(aborts(small_twice_alone) == 1, "small block freed twice, alone in its run: no abort");
    CHECK(aborts(small_twice_not_last) == 1, "small block freed twice, not the last freed: no abort");
    CHECK(aborts(large_twice) == 1, "large block freed twice: no abort");
    CHECK(aborts(marker_in_live_data) == 0, "live block holding the marker: aborted");

    T_END("double_free");
}
