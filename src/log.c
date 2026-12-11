#define _GNU_SOURCE   /* pipe2 */
#include "log.h"
#include "state.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/stat.h>

static pthread_t log_thread;
static int       log_started;

static void emit(const char *line)
{
    if (!*line)
        return;
    int prio = LOG_NOTICE;
    if (strstr(line, "ERROR"))
        prio = LOG_ERR;
    else if (strstr(line, "WARNING") || strstr(line, "warning"))
        prio = LOG_WARNING;
    syslog(prio, "%s", line);
}

static void *reader(void *arg)
{
    int    fd = (int)(intptr_t)arg;
    char   buf[4096];
    size_t len = 0;

    for (;;) {
        ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        len += (size_t)n;

        char *start = buf, *nl;
        while ((nl = memchr(start, '\n', (size_t)(buf + len - start))) != NULL) {
            *nl = '\0';
            emit(start);
            start = nl + 1;
        }
        len -= (size_t)(start - buf);
        memmove(buf, start, len);
        if (len == sizeof(buf) - 1) {       /* a line longer than the buffer */
            buf[len] = '\0';
            emit(buf);
            len = 0;
        }
    }
    if (len > 0) {
        buf[len] = '\0';
        emit(buf);
    }
    close(fd);
    return NULL;
}

int lr_log_to_syslog(void)
{
    struct stat err_st, null_st;
    if (log_started || fstat(STDERR_FILENO, &err_st) != 0 ||
        stat("/dev/null", &null_st) != 0)
        return 0;
    if (!S_ISCHR(err_st.st_mode) || err_st.st_rdev != null_st.st_rdev)
        return 0;       /* stderr goes somewhere: leave it there */

    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0)
        return -1;
    openlog("liveraid", LOG_PID | LOG_NDELAY, LOG_DAEMON);
    if (lr_thread_create(&log_thread, reader, (void *)(intptr_t)p[0]) != 0) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    /* Shared by the dup: stderr does not block either. */
    fcntl(p[1], F_SETFL, fcntl(p[1], F_GETFL) | O_NONBLOCK);
    dup2(p[1], STDERR_FILENO);
    close(p[1]);
    log_started = 1;
    return 1;
}

void lr_log_finish(void)
{
    if (!log_started)
        return;
    /* Closing the last write end lets the reader see the end. */
    int null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (null_fd >= 0) {
        dup2(null_fd, STDERR_FILENO);
        close(null_fd);
    } else {
        close(STDERR_FILENO);
    }
    pthread_join(log_thread, NULL);
    log_started = 0;
    closelog();
}
