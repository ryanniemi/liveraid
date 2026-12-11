#include "lock.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

static void lock_write_state(int fd, const char *state)
{
    if (fd < 0)
        return;
    char buf[64];
    int  n = snprintf(buf, sizeof(buf), "%s %ld\n", state, (long)getpid());
    /* Overwrite in place, then cut: a reader never sees an empty file. */
    if (pwrite(fd, buf, (size_t)n, 0) == n) {
        if (ftruncate(fd, n) != 0) {
            /* a longer old line leaves a tail; the first line still parses */
        }
    }
}

/* Read "STATE PID" from the lock file.  Returns 1 if the holder is stopping. */
static int lock_read_state(int fd, long *pid)
{
    char buf[64];
    ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
    if (pid)
        *pid = 0;
    if (n <= 0)
        return 0;
    buf[n] = '\0';

    char state[16] = "";
    long p = 0;
    sscanf(buf, "%15s %ld", state, &p);
    if (pid)
        *pid = p;
    return strcmp(state, "stopping") == 0;
}

int lr_lock_acquire(const char *content_path, long *holder_pid)
{
    char path[PATH_MAX + 8];
    snprintf(path, sizeof(path), "%s.lock", content_path);

    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        fprintf(stderr, "liveraid: cannot open lock file '%s': %s\n",
                path, strerror(errno));
        return -1;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno != EWOULDBLOCK) {
            fprintf(stderr, "liveraid: cannot lock '%s': %s\n",
                    path, strerror(errno));
            close(fd);
            return -1;
        }

        /* A daemon whose filesystem has just been unmounted needs a moment
         * to notice and mark itself stopping, so a holder that still says
         * "running" gets a short grace period before it is believed. */
        long pid = 0;
        int  stopping = 0, got = 0;
        for (int tries = 0; tries < 40; tries++) {
            if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
                got = 1;
                break;
            }
            if (lock_read_state(fd, &pid)) {
                stopping = 1;
                break;
            }
            usleep(50 * 1000);
        }
        if (got) {
            lock_write_state(fd, "running");
            return fd;
        }
        if (!stopping) {
            if (holder_pid)
                *holder_pid = pid;
            close(fd);
            return LR_LOCK_BUSY;
        }

        fprintf(stderr, "liveraid: waiting for the previous liveraid process "
                        "(pid %ld) to finish shutting down\n", pid);
        while (flock(fd, LOCK_EX) != 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "liveraid: cannot lock '%s': %s\n",
                    path, strerror(errno));
            close(fd);
            return -1;
        }
    }

    lock_write_state(fd, "running");
    return fd;
}

void lr_lock_set_running(int fd)
{
    lock_write_state(fd, "running");
}

void lr_lock_set_stopping(int fd)
{
    lock_write_state(fd, "stopping");
}

void lr_lock_release(int fd)
{
    if (fd < 0)
        return;
    flock(fd, LOCK_UN);
    close(fd);
}
