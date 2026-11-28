/* Minimal check/report helpers shared by the tests. */
#ifndef ZMALLOC_TEST_H
#define ZMALLOC_TEST_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

static int t_fail, t_pass;

#define CHECK(cond, ...) do { \
    if (cond) t_pass++; \
    else { t_fail++; fprintf(stderr, "  FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } \
} while (0)

#define T_END(name) do { \
    fprintf(stderr, "%s: %d checks, %d failed\n", name, t_pass + t_fail, t_fail); \
    return t_fail ? 1 : 0; \
} while (0)

/* resident set size in kB from /proc/self/statm (Linux) */
static inline long t_rss_kb(void)
{
    char buf[128];
    int fd = open("/proc/self/statm", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    char *e;
    strtol(buf, &e, 10);
    return strtol(e, &e, 10) * (long)(sysconf(_SC_PAGESIZE) / 1024);
}

/* true when the process is running on zmalloc (LD_PRELOAD or linked in) */
static inline int t_on_zmalloc(void)
{
    const char *v = getenv("ZMALLOC_TEST_ON");
    return v && *v == '1';
}

#endif
