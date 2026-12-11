#define _GNU_SOURCE
#include "test_harness.h"
#include "metadata.h"
#include "state.h"
#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * Memory running out while the content file is saved or loaded.  malloc,
 * calloc and realloc are replaced here (glibc lets a program do that, and
 * calls them from inside the library too, stdio included): when armed, the
 * Nth allocation fails.  Each test runs its operation with N = 0, 1, 2, ...
 * until it gets through without reaching N, so every allocation it makes
 * fails once.  A failed save must leave the file on disk as it was; a load
 * must either refuse or give every record, never part of them.
 *
 * Not built with the sanitizers: they replace malloc themselves.
 */

extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);

static long g_fail_at = -1;     /* armed: the allocation that fails */
static long g_count;            /* allocations since arming */

static int fail_now(void)
{
    if (g_fail_at < 0)
        return 0;
    return g_count++ == g_fail_at;
}

void *malloc(size_t n)
{
    if (fail_now()) {
        errno = ENOMEM;
        return NULL;
    }
    return __libc_malloc(n);
}

void *calloc(size_t a, size_t b)
{
    if (fail_now()) {
        errno = ENOMEM;
        return NULL;
    }
    return __libc_calloc(a, b);
}

void *realloc(void *p, size_t n)
{
    if (fail_now()) {
        errno = ENOMEM;
        return NULL;
    }
    return __libc_realloc(p, n);
}

/* stderr off while allocations fail: each failure is reported there. */
static int g_saved_err = -1;
static void quiet(void)
{
    fflush(stderr);
    g_saved_err = dup(2);
    int nul = open("/dev/null", O_WRONLY);
    dup2(nul, 2);
    close(nul);
}
static void loud(void)
{
    fflush(stderr);
    dup2(g_saved_err, 2);
    close(g_saved_err);
}

static void arm(long n)  { g_count = 0; g_fail_at = n; }
static int  disarm(void) { int hit = g_fail_at >= 0 && g_count > g_fail_at;
                           g_fail_at = -1; return hit; }

static char CONTENT[512];
static char DRIVE[512];

static void make_config(lr_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->block_size       = 65536;
    cfg->placement_policy = LR_PLACE_ROUNDROBIN;
    cfg->parity_threads   = 1;
    snprintf(cfg->drives[0].name, 64, "d0");
    snprintf(cfg->drives[0].dir, PATH_MAX, "%s", DRIVE);
    cfg->drive_count = 1;
    snprintf(cfg->content_paths[0], PATH_MAX, "%s", CONTENT);
    cfg->content_count = 1;
}

#define NFILES 40
#define NDIRS  5
#define NLINKS 5

/* A state with NFILES files (plus `extra` more), NDIRS directory records
 * and NLINKS symlinks. */
static void fill_state(lr_state *s, int extra)
{
    for (int i = 0; i < NDIRS; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/dir%d", i);
        lr_dir *d = lr_dir_new(p);
        d->mode = S_IFDIR | 0755;
        state_insert_dir(s, d);
    }
    for (int i = 0; i < NFILES + extra; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/dir%d/file|%d\nx", i % NDIRS, i);
        lr_file *f = lr_file_new(s, 0, p);
        f->block_count      = 2;
        f->parity_pos_start = alloc_positions(&s->drives[0].pos_alloc, 2);
        f->size             = 65536 + i;
        f->mode             = S_IFREG | 0644;
        f->mtime_sec        = 1600000000 + i;
        state_insert_file(s, f);
    }
    for (int i = 0; i < NLINKS; i++) {
        char p[64], t[64];
        snprintf(p, sizeof(p), "/link%d", i);
        snprintf(t, sizeof(t), "dir%d/file|%d", i, i);
        state_insert_symlink(s, lr_symlink_new(p, t));
    }
}

static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    char  *buf = __libc_malloc(1 << 20);
    size_t n = fread(buf, 1, (1 << 20) - 1, f);
    fclose(f);
    buf[n] = '\0';
    *len = n;
    return buf;
}

/* Is anything but the content file itself (a temporary file) left beside it? */
static int temp_left(void)
{
    char cmd[1200];
    snprintf(cmd, sizeof(cmd), "ls -a %s.* 2>/dev/null | grep -q .", CONTENT);
    return system(cmd) == 0;
}

/* A save that runs out of memory at any allocation leaves the content file
 * byte for byte as it was, and no temporary file; one that gets through
 * writes the new state. */
static void test_save_oom(void)
{
    lr_config cfg; make_config(&cfg);
    unlink(CONTENT);
    lr_state s; state_init(&s, &cfg);
    fill_state(&s, 0);
    ASSERT_INT_EQ(metadata_save(&s), 0);
    size_t blen;
    char *before = slurp(CONTENT, &blen);
    ASSERT(before != NULL);

    /* One more file: a save that gets through writes it. */
    lr_file *f = lr_file_new(&s, 0, "/new.bin");
    f->mode = S_IFREG | 0644;
    state_insert_file(&s, f);

    int  bad = 0, failures = 0;
    long n;
    quiet();
    for (n = 0; n < 100000; n++) {
        arm(n);
        int rc = metadata_save(&s);
        int hit = disarm();
        if (!hit) {
            ASSERT_INT_EQ(rc, 0);       /* got through without failing */
            break;
        }
        failures++;
        size_t alen;
        char *after = slurp(CONTENT, &alen);
        if (rc == 0) {
            /* Ran out somewhere it could do without: the new state. */
            if (!after || !strstr(after, "|/new.bin|"))
                bad++;
        } else if (!after || alen != blen || memcmp(after, before, blen) != 0) {
            if (bad++ < 3)
                printf("    allocation %ld: save failed and changed the file\n", n);
        }
        if (temp_left() && bad++ < 3)
            printf("    allocation %ld: a temporary file was left\n", n);
        free(after);
    }
    loud();
    printf("    %d allocations failed in turn\n", failures);
    ASSERT(failures >= 2);
    ASSERT_INT_EQ(bad, 0);
    size_t alen;
    char *after = slurp(CONTENT, &alen);
    ASSERT(after && strstr(after, "|/new.bin|"));
    free(after);
    free(before);
    state_done(&s);
    unlink(CONTENT);
}

/* A load that runs out of memory refuses (-1): it never reports success
 * with part of the records. */
static void test_load_oom(void)
{
    lr_config cfg; make_config(&cfg);
    unlink(CONTENT);
    {
        lr_state s; state_init(&s, &cfg);
        fill_state(&s, 0);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    int  bad = 0, failures = 0;
    long n;
    quiet();
    for (n = 0; n < 100000; n++) {
        lr_state s; state_init(&s, &cfg);
        arm(n);
        int rc = metadata_load(&s);
        int hit = disarm();
        int whole = s.file_list.count == NFILES && s.dir_list.count == NDIRS &&
                    s.symlink_list.count == NLINKS;
        if (!hit) {
            ASSERT_INT_EQ(rc, 0);
            ASSERT(whole);
            state_done(&s);
            break;
        }
        failures++;
        if (rc == 0 && !whole && bad++ < 3)
            printf("    allocation %ld: load succeeded with %u files, %u dirs, "
                   "%u symlinks\n", n, (unsigned)s.file_list.count,
                   (unsigned)s.dir_list.count, (unsigned)s.symlink_list.count);
        state_done(&s);
    }
    loud();
    printf("    %d allocations failed in turn\n", failures);
    ASSERT(failures > 5);
    ASSERT_INT_EQ(bad, 0);
    unlink(CONTENT);
}

int main(void)
{
    printf("test_oom\n");
    test_path(CONTENT, sizeof(CONTENT), "oom.content");
    test_path(DRIVE, sizeof(DRIVE), "d0");
    mkdir(DRIVE, 0755);
    RUN(test_save_oom);
    RUN(test_load_oom);
    char bm[600];
    snprintf(bm, sizeof(bm), "%s.lock", CONTENT);
    unlink(bm);
    REPORT();
}
