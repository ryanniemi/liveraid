#include "test_harness.h"
#include "lock.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

static char CONTENT[512], LOCKFILE[600];     /* set in main (test_path) */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void read_lockfile(char *buf, size_t sz)
{
    FILE *f = fopen(LOCKFILE, "r");
    buf[0] = '\0';
    if (f) {
        if (!fgets(buf, (int)sz, f))
            buf[0] = '\0';
        fclose(f);
    }
}

/* One holder at a time; the file names it; a release lets the next one in. */
static void test_exclusive(void)
{
    unlink(LOCKFILE);
    int fd = lr_lock_acquire(CONTENT, NULL);
    ASSERT(fd >= 0);

    char line[64], want[64];
    read_lockfile(line, sizeof(line));
    snprintf(want, sizeof(want), "running %ld\n", (long)getpid());
    ASSERT_STR_EQ(line, want);

    /* A second taker (its own open file, as another process would have) is
     * refused and told who holds the array. */
    long pid = -1;
    ASSERT_INT_EQ(lr_lock_acquire(CONTENT, &pid), LR_LOCK_BUSY);
    ASSERT_INT_EQ(pid, (long)getpid());

    lr_lock_release(fd);
    fd = lr_lock_acquire(CONTENT, NULL);
    ASSERT(fd >= 0);
    lr_lock_release(fd);
    unlink(LOCKFILE);
}

static void *release_later(void *arg)
{
    int fd = *(int *)arg;
    struct timespec ts = { 0, 400 * 1000000L };
    nanosleep(&ts, NULL);
    lr_lock_release(fd);
    return NULL;
}

/* A holder that says it is stopping is waited for, not reported busy. */
static void test_waits_for_stopping_holder(void)
{
    unlink(LOCKFILE);
    int fd = lr_lock_acquire(CONTENT, NULL);
    ASSERT(fd >= 0);
    lr_lock_set_stopping(fd);

    char line[64];
    read_lockfile(line, sizeof(line));
    ASSERT(strncmp(line, "stopping ", 9) == 0);

    pthread_t t;
    ASSERT_INT_EQ(pthread_create(&t, NULL, release_later, &fd), 0);

    double t0 = now_s();
    int fd2 = lr_lock_acquire(CONTENT, NULL);
    double waited = now_s() - t0;
    pthread_join(t, NULL);

    ASSERT(fd2 >= 0);
    ASSERT(waited > 0.2 && waited < 5.0);
    read_lockfile(line, sizeof(line));
    ASSERT(strncmp(line, "running ", 8) == 0);          /* ours now */

    lr_lock_release(fd2);
    unlink(LOCKFILE);
}

/* A holder that goes away while it still says "running" (it had only just
 * been unmounted) is given a moment rather than reported busy at once. */
static void test_grace_for_exiting_holder(void)
{
    unlink(LOCKFILE);
    int fd = lr_lock_acquire(CONTENT, NULL);
    ASSERT(fd >= 0);

    pthread_t t;
    ASSERT_INT_EQ(pthread_create(&t, NULL, release_later, &fd), 0);
    int fd2 = lr_lock_acquire(CONTENT, NULL);
    pthread_join(t, NULL);
    ASSERT(fd2 >= 0);

    lr_lock_release(fd2);
    lr_lock_release(-1);                                /* harmless */
    lr_lock_set_stopping(-1);
    unlink(LOCKFILE);
}

int main(void)
{
    printf("test_lock\n");
    test_path(CONTENT, sizeof(CONTENT), "lock.content");
    snprintf(LOCKFILE, sizeof(LOCKFILE), "%s.lock", CONTENT);
    RUN(test_exclusive);
    RUN(test_waits_for_stopping_holder);
    RUN(test_grace_for_exiting_holder);
    REPORT();
}
