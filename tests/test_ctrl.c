#define _XOPEN_SOURCE 700
#include "test_harness.h"
#include "ctrl.h"
#include "state.h"
#include "config.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

/*
 * The control server's protocol and connection handling, over a real
 * socket, on a state with one drive and no parity or journal: replies to
 * commands it cannot carry out, the connection limit, and a stop that does
 * not wait on idle clients.
 */

static lr_state g_s;            /* too large for the stack */
static lr_ctrl  g_c;
static char     g_content[512];

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int server_up(void)
{
    lr_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.block_size = 65536;
    cfg.parity_threads = 1;
    snprintf(cfg.drives[0].name, sizeof(cfg.drives[0].name), "d1");
    test_path(cfg.drives[0].dir, sizeof(cfg.drives[0].dir), "d1");
    mkdir(cfg.drives[0].dir, 0700);
    cfg.drive_count = 1;
    test_path(g_content, sizeof(g_content), "c.content");
    snprintf(cfg.content_paths[0], sizeof(cfg.content_paths[0]), "%s", g_content);
    cfg.content_count = 1;
    if (state_init(&g_s, &cfg) != 0)
        return -1;
    memset(&g_c, 0, sizeof(g_c));
    if (ctrl_open(&g_c, &g_s) != 0 || ctrl_start(&g_c) != 0)
        return -1;
    return 0;
}

static void server_down(void)
{
    ctrl_stop(&g_c);
    state_done(&g_s);
}

static int connect_ctrl(void)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    int len = snprintf(a.sun_path, sizeof(a.sun_path), "%s.ctrl", g_content);
    if (fd < 0 || len >= (int)sizeof(a.sun_path) ||
        connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

/* Everything the server sends until it closes, as a string (static). */
static const char *read_all(int fd)
{
    static char buf[16384];
    size_t n = 0;
    ssize_t r;
    while (n < sizeof(buf) - 1 && (r = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0)
        n += (size_t)r;
    buf[n] = '\0';
    return buf;
}

/* One command, its whole reply. */
static const char *ask(const char *line)
{
    int fd = connect_ctrl();
    if (fd < 0)
        return "(no connection)";
    if (write(fd, line, strlen(line)) != (ssize_t)strlen(line)) {
        close(fd);
        return "(write failed)";
    }
    const char *r = read_all(fd);
    close(fd);
    return r;
}

static void test_replies(void)
{
    ASSERT_INT_EQ(server_up(), 0);

    ASSERT_STR_EQ(ask("status\n"),
                  "status levels=0 valid=- parked=- resync=- dirty=0 stale=0 "
                  "retry_in=0 absent=- hung=- busy=- scrub=0 scrub_pos=- "
                  "parity_full=0 checksums=off\n");
    ASSERT_STR_EQ(ask("status\r\n"), ask("status\n"));      /* CR stripped */
    ASSERT_STR_EQ(ask("bogus\n"), "error unknown command\n");
    ASSERT_STR_EQ(ask("scrub\n"), "error no parity configured\n");
    ASSERT_STR_EQ(ask("scrub repair\n"), "error no parity configured\n");
    ASSERT_STR_EQ(ask("scrub-stop\n"), "error no scrub is running\n");
    ASSERT_STR_EQ(ask("\n"), "error unknown command\n");    /* an empty line */

    /* A line longer than the server reads is not taken for a command. */
    char longline[9000];
    memset(longline, 'a', sizeof(longline) - 2);
    longline[sizeof(longline) - 2] = '\n';
    longline[sizeof(longline) - 1] = '\0';
    ASSERT_STR_EQ(ask(longline), "error unknown command\n");

    /* A rebuild of a drive the array does not have. */
    ASSERT_STR_EQ(ask("rebuild nosuch\n"), "error drive 'nosuch' not found\n");

    /* A drive name longer than any drive's is refused as usage. */
    static char cmd[4200], want[PATH_MAX + 4400];
    char name[4001];
    memset(name, 'n', 4000);
    name[4000] = '\0';
    snprintf(cmd, sizeof(cmd), "rebuild %s\n", name);
    ASSERT_STR_EQ(ask(cmd), "error usage: rebuild DRIVE [init] [dir=PATH]\n");

    /* A reply over 4 KiB that echoes what the client sent (a dir= path the
     * drive is not at) comes back whole. */
    name[0] = '/';
    snprintf(cmd, sizeof(cmd), "rebuild d1 dir=%s\n", name);
    snprintf(want, sizeof(want), "error drive 'd1' is at %s in the mounted "
             "array, not at %s as the config says: unmount, mount with the "
             "new config, then rebuild\n", g_s.drives[0].dir, name);
    const char *r = ask(cmd);
    ASSERT(strlen(r) > 4096);
    ASSERT_STR_EQ(r, want);

    server_down();
}

/* Four connections are served at once; a fifth is told so and closed, and
 * once one goes the next is served again. */
static void test_connection_limit(void)
{
    ASSERT_INT_EQ(server_up(), 0);
    int fds[LR_CTRL_CONNS];
    for (int i = 0; i < LR_CTRL_CONNS; i++) {
        fds[i] = connect_ctrl();
        ASSERT(fds[i] >= 0);
    }
    struct timespec settle = { 0, 100 * 1000000 };
    nanosleep(&settle, NULL);
    int extra = connect_ctrl();
    ASSERT(extra >= 0);
    ASSERT_STR_EQ(read_all(extra), "error busy: too many connections\n");
    close(extra);

    close(fds[0]);
    nanosleep(&settle, NULL);
    ASSERT(strncmp(ask("status\n"), "status levels=0 ", 16) == 0);

    /* Stopping does not wait on the clients that never send anything. */
    double t0 = now_s();
    server_down();
    ASSERT(now_s() - t0 < 1.5);
    for (int i = 1; i < LR_CTRL_CONNS; i++) {
        const char *got = read_all(fds[i]);
        ASSERT_STR_EQ(got, "");                     /* closed, nothing said */
        close(fds[i]);
    }
}

int main(void)
{
    printf("test_ctrl\n");
    RUN(test_replies);
    RUN(test_connection_limit);
    REPORT();
}
