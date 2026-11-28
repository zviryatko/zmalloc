/*
 * runstat — run a command, print its wall/CPU time, peak RSS and page faults
 * as key=value pairs, together with every "ZMALLOC:key=value ..." line the
 * command printed on stdout or stderr.
 *
 *   runstat cmd args...
 *
 * Other output of the command is discarded unless RUNSTAT_LOG names a file.
 * If the command fails, the last 4 KB of its output go to stderr.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: runstat cmd args...\n"); return 2; }
    int pfd[2];
    if (pipe(pfd)) { perror("pipe"); return 2; }

    double t0 = now_ms();
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 2; }
    if (pid == 0) {
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        close(pfd[0]);
        close(pfd[1]);
        execvp(argv[1], argv + 1);
        perror(argv[1]);
        _exit(127);
    }
    close(pfd[1]);

    const char *logpath = getenv("RUNSTAT_LOG");
    FILE *log = logpath ? fopen(logpath, "a") : NULL;
    static char zmb[65536];
    static char tail[4096];
    size_t zl = 0, tl = 0;
    static char line[65536];
    size_t ll = 0;
    char buf[8192];
    ssize_t n;
    while ((n = read(pfd[0], buf, sizeof buf)) > 0) {
        if (log) fwrite(buf, 1, (size_t)n, log);
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (tl < sizeof tail - 1) tail[tl++] = c;
            else { memmove(tail, tail + 1, sizeof tail - 2); tail[sizeof tail - 2] = c; }
            if (c != '\n') { if (ll < sizeof line - 1) line[ll++] = c; continue; }
            line[ll] = 0;
            if (!strncmp(line, "ZMALLOC:", 8)) {
                size_t len = strlen(line + 8);
                if (zl + len + 2 < sizeof zmb) {
                    zmb[zl++] = ' ';
                    memcpy(zmb + zl, line + 8, len);
                    zl += len;
                }
            }
            ll = 0;
        }
    }
    close(pfd[0]);
    if (log) fclose(log);

    int status;
    struct rusage ru;
    wait4(pid, &status, 0, &ru);
    double t1 = now_ms();
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    zmb[zl] = 0;
    printf("exit=%d wall_ms=%.1f user_ms=%.1f sys_ms=%.1f maxrss_kb=%ld minflt=%ld majflt=%ld%s\n",
           code, t1 - t0,
           ru.ru_utime.tv_sec * 1e3 + ru.ru_utime.tv_usec / 1e3,
           ru.ru_stime.tv_sec * 1e3 + ru.ru_stime.tv_usec / 1e3,
           ru.ru_maxrss, ru.ru_minflt, ru.ru_majflt, zmb);
    if (code) {
        tail[tl] = 0;
        fprintf(stderr, "runstat: command exited %d; output tail:\n%s\n", code, tail);
    }
    return code;
}
