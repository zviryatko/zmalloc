/*
 * Thread and fork rules (POSIX: malloc is thread-safe; a block may be freed
 * by a thread other than the one that allocated it; after fork() the child
 * may call malloc, which libc guarantees through atfork handlers):
 *
 *   - 8 threads allocate, verify and free their own blocks concurrently
 *   - half of the blocks are handed over and freed by another thread
 *   - the parent forks while other threads are allocating; the child must be
 *     able to allocate and exit cleanly (no lock inherited in a held state)
 */
#include <pthread.h>
#include <stdint.h>
#include <sys/wait.h>
#include "test.h"

#define THREADS 8
#define OPS 60000
#define SLOTS 512
#define MAILBOX 4096

struct blk { unsigned char *p; size_t n; unsigned char pat; };
static struct blk mailbox[MAILBOX];
static size_t mail_n;
static pthread_mutex_t mail_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int errors;

static uint64_t rnd(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }

static void verify(const struct blk *b)
{
    for (size_t i = 0; i < b->n; i += (b->n < 128 ? 1 : 31))
        if (b->p[i] != b->pat) { __sync_fetch_and_add(&errors, 1); return; }
    if (b->p[b->n - 1] != b->pat) __sync_fetch_and_add(&errors, 1);
}

static void *worker(void *arg)
{
    uint64_t s = 0x9E3779B97F4A7C15ull * (uint64_t)(uintptr_t)arg + 1;
    struct blk tab[SLOTS] = { { 0, 0, 0 } };
    for (int op = 0; op < OPS; op++) {
        struct blk *b = &tab[rnd(&s) % SLOTS];
        if (!b->p) {
            size_t n = rnd(&s) % 100 < 85 ? 1 + rnd(&s) % 1024 : 1024 + rnd(&s) % 200000;
            b->p = malloc(n);
            if (!b->p) { __sync_fetch_and_add(&errors, 1); continue; }
            b->n = n;
            b->pat = (unsigned char)(rnd(&s) | 1);
            memset(b->p, b->pat, n);
            continue;
        }
        verify(b);
        uint64_t k = rnd(&s) % 100;
        if (k < 50) {
            free(b->p);
            b->p = NULL;
        } else if (k < 75) {
            pthread_mutex_lock(&mail_lock);
            if (mail_n < MAILBOX) { mailbox[mail_n++] = *b; b->p = NULL; }
            pthread_mutex_unlock(&mail_lock);
        } else {
            struct blk m = { 0, 0, 0 };
            pthread_mutex_lock(&mail_lock);
            if (mail_n) m = mailbox[--mail_n];
            pthread_mutex_unlock(&mail_lock);
            if (m.p) { verify(&m); free(m.p); }
        }
    }
    for (int i = 0; i < SLOTS; i++) if (tab[i].p) { verify(&tab[i]); free(tab[i].p); }
    return NULL;
}

static volatile int stop_churn;
static void *churn(void *arg)
{
    (void)arg;
    while (!stop_churn) {
        void *p[64];
        for (int i = 0; i < 64; i++) p[i] = malloc(1 + (size_t)i * 100);
        for (int i = 0; i < 64; i++) free(p[i]);
    }
    return NULL;
}

int main(void)
{
    pthread_t th[THREADS];
    for (int i = 0; i < THREADS; i++) pthread_create(&th[i], NULL, worker, (void *)(uintptr_t)(i + 1));
    for (int i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
    for (size_t i = 0; i < mail_n; i++) { verify(&mailbox[i]); free(mailbox[i].p); }
    CHECK(errors == 0, "%d content errors or failed allocations across threads", errors);

    /* fork while two threads are allocating */
    pthread_t c1, c2;
    pthread_create(&c1, NULL, churn, NULL);
    pthread_create(&c2, NULL, churn, NULL);
    int ok_children = 0;
    for (int round = 0; round < 20; round++) {
        pid_t pid = fork();
        if (pid == 0) {
            /* child: allocate a lot, verify, exit 0; a held lock would hang here */
            unsigned char *b[2000];
            for (int i = 0; i < 2000; i++) { b[i] = malloc(1 + (size_t)i * 7); if (!b[i]) _exit(2); memset(b[i], 7, 1 + (size_t)i * 7); }
            for (int i = 0; i < 2000; i++) { if (b[i][i * 7] != 7) _exit(3); free(b[i]); }
            void *big = malloc(5 << 20);
            if (!big) _exit(4);
            free(big);
            _exit(0);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) ok_children++;
    }
    stop_churn = 1;
    pthread_join(c1, NULL);
    pthread_join(c2, NULL);
    CHECK(ok_children == 20, "only %d of 20 forked children could allocate and exit", ok_children);

    T_END("threads");
}
