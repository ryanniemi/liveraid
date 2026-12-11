#define _GNU_SOURCE
#include "test_harness.h"
#include "state.h"
#include "config.h"
#include "dcall.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static char     g_root[64];
static lr_state g_s;            /* too large for the stack */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void path_of(char *out, size_t sz, const char *name)
{
    snprintf(out, sz, "%s/d0/%s", g_root, name);
}

static void setup(unsigned timeout_s)
{
    lr_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.block_size       = 65536;
    cfg.placement_policy = LR_PLACE_ROUNDROBIN;
    cfg.parity_threads   = 1;
    cfg.drive_timeout_s  = timeout_s;
    snprintf(cfg.drives[0].name, 64, "d0");
    snprintf(cfg.drives[0].dir, PATH_MAX, "%s/d0", g_root);
    cfg.drive_count = 1;
    state_init(&g_s, &cfg);
    ASSERT_INT_EQ(dcall_init(&g_s), 0);
}

static void teardown(void)
{
    dcall_done(&g_s);
    state_done(&g_s);
}

/* Through the pool, each call gives what the system call gives: its
 * result, the data it reads, and errno when it fails. */
static void test_calls_through_pool(void)
{
    setup(5);
    char a[PATH_MAX], b[PATH_MAX], dir[PATH_MAX];
    path_of(a, sizeof(a), "a");
    path_of(b, sizeof(b), "b");
    path_of(dir, sizeof(dir), "sub");

    int fd = dc_open(&g_s, 0, a, O_RDWR | O_CREAT | O_EXCL, 0640);
    ASSERT(fd >= 0);
    ASSERT_INT_EQ(write(fd, "hello", 5), 5);
    struct stat st;
    ASSERT_INT_EQ(dc_fstat(&g_s, 0, fd, &st), 0);
    ASSERT_INT_EQ(st.st_size, 5);
    ASSERT_INT_EQ(dc_close(&g_s, 0, fd), 0);

    errno = 0;
    ASSERT_INT_EQ(dc_open(&g_s, 0, a, O_RDWR | O_CREAT | O_EXCL, 0640), -1);
    ASSERT_INT_EQ(errno, EEXIST);
    ASSERT_INT_EQ(dc_lstat(&g_s, 0, b, &st), -1);
    ASSERT_INT_EQ(errno, ENOENT);

    ASSERT_INT_EQ(dc_rename(&g_s, 0, a, b), 0);
    ASSERT_INT_EQ(dc_chmod(&g_s, 0, b, 0600), 0);
    ASSERT_INT_EQ(dc_lstat(&g_s, 0, b, &st), 0);
    ASSERT_INT_EQ(st.st_mode & 07777, 0600);
    ASSERT_INT_EQ(dc_truncate(&g_s, 0, b, 3), 0);

    char buf[65536];
    memset(buf, 0x55, sizeof(buf));
    ASSERT_INT_EQ(dc_read_block(&g_s, 0, b, 0, 3, buf, sizeof(buf)), 0);
    ASSERT(memcmp(buf, "hel", 3) == 0 && buf[3] == 0 && buf[65535] == 0);
    ASSERT_INT_EQ(dc_read_block(&g_s, 0, b, 0, 5, buf, sizeof(buf)), -1);  /* short */

    ASSERT_INT_EQ(dc_lsetxattr(&g_s, 0, b, "user.k", "vv", 2, 0) == 0 ||
                  errno == ENOTSUP, 1);
    ASSERT_INT_EQ(dc_mkdir(&g_s, 0, dir, 0755), 0);
    ASSERT_INT_EQ(dc_dir_has_entries(&g_s, 0, dir), 0);
    ASSERT_INT_EQ(dc_rmdir(&g_s, 0, dir), 0);
    ASSERT_INT_EQ(dc_unlink(&g_s, 0, b), 0);
    ASSERT(!__atomic_load_n(&g_s.drives[0].hung, __ATOMIC_ACQUIRE));
    teardown();
}

/* A call that does not finish (an open of a FIFO with no writer, as a read
 * from a drive that hangs) gives up after the time limit with EIO, and the
 * drive is hung: treated as missing, every later call failing at once.
 * When the call finishes, the file it opened is closed and the drive is
 * used again. */
static void test_hung_drive(void)
{
    setup(1);
    char fifo[PATH_MAX], other[PATH_MAX];
    path_of(fifo, sizeof(fifo), "fifo");
    path_of(other, sizeof(other), "other");
    ASSERT_INT_EQ(mkfifo(fifo, 0600), 0);
    ASSERT_INT_EQ(close(open(other, O_WRONLY | O_CREAT, 0600)), 0);

    double t0 = now_s();
    errno = 0;
    ASSERT_INT_EQ(dc_open(&g_s, 0, fifo, O_RDONLY, 0), -1);
    ASSERT_INT_EQ(errno, EIO);
    double waited = now_s() - t0;
    ASSERT(waited >= 0.9 && waited < 3.0);
    ASSERT(__atomic_load_n(&g_s.drives[0].hung, __ATOMIC_ACQUIRE));
    ASSERT(state_drive_absent(&g_s, 0));

    /* While hung: at once, without touching the drive. */
    struct stat st;
    t0 = now_s();
    ASSERT_INT_EQ(dc_lstat(&g_s, 0, other, &st), -1);
    ASSERT_INT_EQ(errno, EIO);
    ASSERT(now_s() - t0 < 0.5);

    /* The drive answers: the open finishes, is closed, the drive is back. */
    int w = open(fifo, O_WRONLY | O_NONBLOCK);
    ASSERT(w >= 0);
    for (int i = 0; i < 200 && __atomic_load_n(&g_s.drives[0].hung, __ATOMIC_ACQUIRE); i++)
        usleep(10000);
    close(w);
    ASSERT(!__atomic_load_n(&g_s.drives[0].hung, __ATOMIC_ACQUIRE));
    ASSERT_INT_EQ(__atomic_load_n(&g_s.drive_answered, __ATOMIC_ACQUIRE), 1);
    ASSERT_INT_EQ(dc_lstat(&g_s, 0, other, &st), 0);

    unlink(fifo);
    unlink(other);
    teardown();
}

/* A directory listed in the pool, in place, and not at all: every entry
 * but . and .. with its type, a listing larger than the first buffer, an
 * empty directory, errno for one that is missing or not a directory.  And
 * stat (follows a link) and fsync through the pool. */
static void check_listing(unsigned timeout_s)
{
    setup(timeout_s);
    char dir[PATH_MAX], p[PATH_MAX + 300];
    path_of(dir, sizeof(dir), "list");
    ASSERT_INT_EQ(mkdir(dir, 0755), 0);

    char  *buf = NULL;
    size_t len = 99;
    ASSERT_INT_EQ(dc_list_dir(&g_s, 0, dir, &buf, &len), 0);
    ASSERT_INT_EQ((int)len, 0);
    free(buf);

    /* 300 files with 40-byte names (12 KiB of records), one directory. */
    for (int i = 0; i < 300; i++) {
        snprintf(p, sizeof(p), "%s/f%039d", dir, i);
        ASSERT_INT_EQ(close(open(p, O_WRONLY | O_CREAT, 0600)), 0);
    }
    snprintf(p, sizeof(p), "%s/subdir", dir);
    ASSERT_INT_EQ(mkdir(p, 0755), 0);
    buf = NULL;
    ASSERT_INT_EQ(dc_list_dir(&g_s, 0, dir, &buf, &len), 0);
    int files = 0, dirs = 0, other = 0, seen150 = 0;
    for (size_t off = 0; buf && off < len; ) {
        unsigned char t = (unsigned char)buf[off];
        const char *nm = buf + off + 1;
        off += strlen(nm) + 2;
        if (strcmp(nm, "subdir") == 0 && (t == DT_DIR || t == DT_UNKNOWN))
            dirs++;
        else if (nm[0] == 'f' && strlen(nm) == 40 && (t == DT_REG || t == DT_UNKNOWN))
            files++;
        else
            other++;
        if (strcmp(nm, "f000000000000000000000000000000000000150") == 0)
            seen150 = 1;
    }
    ASSERT_INT_EQ(files, 300);
    ASSERT_INT_EQ(dirs, 1);
    ASSERT_INT_EQ(other, 0);                    /* no . or .. */
    ASSERT(seen150);
    free(buf);

    snprintf(p, sizeof(p), "%s/nope", dir);
    errno = 0;
    ASSERT_INT_EQ(dc_list_dir(&g_s, 0, p, &buf, &len), -1);
    ASSERT_INT_EQ(errno, ENOENT);
    snprintf(p, sizeof(p), "%s/f%039d", dir, 7);
    errno = 0;
    ASSERT_INT_EQ(dc_list_dir(&g_s, 0, p, &buf, &len), -1);
    ASSERT_INT_EQ(errno, ENOTDIR);

    /* stat follows a symlink; lstat does not. */
    char link[PATH_MAX + 16];
    snprintf(link, sizeof(link), "%s.link", dir);
    ASSERT_INT_EQ(symlink(dir, link), 0);
    struct stat st;
    ASSERT_INT_EQ(dc_stat(&g_s, 0, link, &st), 0);
    ASSERT(S_ISDIR(st.st_mode));
    ASSERT_INT_EQ(dc_lstat(&g_s, 0, link, &st), 0);
    ASSERT(S_ISLNK(st.st_mode));
    int fd = dc_open(&g_s, 0, dir, O_RDONLY | O_DIRECTORY, 0);
    ASSERT(fd >= 0);
    ASSERT_INT_EQ(dc_fsync(&g_s, 0, fd), 0);
    close(fd);
    errno = 0;
    ASSERT_INT_EQ(dc_fsync(&g_s, 0, -1), -1);
    ASSERT_INT_EQ(errno, EBADF);

    unlink(link);
    for (int i = 0; i < 300; i++) {
        snprintf(p, sizeof(p), "%s/f%039d", dir, i);
        unlink(p);
    }
    snprintf(p, sizeof(p), "%s/subdir", dir);
    rmdir(p);
    rmdir(dir);
    ASSERT(!__atomic_load_n(&g_s.drives[0].hung, __ATOMIC_ACQUIRE));
    teardown();
}

static void test_list_dir(void)
{
    check_listing(5);           /* through the pool */
    check_listing(0);           /* in place */
}

/* With no time limit, calls are made in place (no pool). */
static void test_no_limit_in_place(void)
{
    setup(0);
    ASSERT(g_s.drives[0].pool != NULL);      /* made, but not used */
    char a[PATH_MAX];
    path_of(a, sizeof(a), "inplace");
    int fd = dc_open(&g_s, 0, a, O_RDWR | O_CREAT, 0600);
    ASSERT(fd >= 0);
    ASSERT_INT_EQ(dc_close(&g_s, 0, fd), 0);
    ASSERT_INT_EQ(dc_unlink(&g_s, 0, a), 0);
    teardown();
}

int main(void)
{
    snprintf(g_root, sizeof(g_root), "/tmp/lr_test_dcall_XXXXXX");
    if (!mkdtemp(g_root)) { perror("mkdtemp"); return 1; }
    char d0[PATH_MAX];
    snprintf(d0, sizeof(d0), "%s/d0", g_root);
    mkdir(d0, 0755);

    RUN(test_calls_through_pool);
    RUN(test_hung_drive);
    RUN(test_no_limit_in_place);
    RUN(test_list_dir);

    rmdir(d0);
    rmdir(g_root);
    REPORT();
}
