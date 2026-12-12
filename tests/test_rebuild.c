#define _XOPEN_SOURCE 700
#include "test_harness.h"
#include "rebuild.h"
#include "config.h"
#include "state.h"
#include "metadata.h"
#include "parity.h"
#include "journal.h"
#include "drive.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <sys/stat.h>

/*
 * The offline rebuild (`liveraid rebuild -c CONF -d DRIVE [-o]`) end to end,
 * without FUSE: an array is built on disk through the library (config file,
 * drive markers, files on two drives, one parity level, content file), real
 * files are taken away or changed, and cmd_rebuild is run as the command
 * line would run it.  No daemon answers on the control socket, so it
 * rebuilds offline.
 */

#define BS 4096

static char g_root[64];
static char g_conf[PATH_MAX];

static int rm_cb(const char *p, const struct stat *st, int flag, struct FTW *f)
{
    (void)st; (void)flag; (void)f;
    return remove(p);
}

/* The array of the test that ran last; removed by the next build_array and
 * at exit, so a test that fails half way leaves nothing behind. */
static void remove_array(void)
{
    if (g_root[0])
        nftw(g_root, rm_cb, 16, FTW_DEPTH | FTW_PHYS);
    g_root[0] = '\0';
}

static void path_in(char *out, size_t n, const char *rel)
{
    snprintf(out, n, "%s/%s", g_root, rel);
}

/* Contents of file k: bytes from a seed, so a copy is never needed. */
static void fill(unsigned char *buf, size_t n, unsigned seed)
{
    for (size_t i = 0; i < n; i++)
        buf[i] = (unsigned char)((seed * 151u + i * 13u + (i >> 9)) & 0xff);
}

struct tfile {
    const char *vpath;
    unsigned    drive;
    size_t      size;
    mode_t      mode;
    time_t      mtime;
    unsigned    seed;
};

static const struct tfile g_files[] = {
    { "/a.bin",          0, 3 * BS,        0640, 1500000000, 1 },
    { "/c.bin",          0, BS + BS / 2,   0600, 1500000100, 2 },
    { "/sub/deep/b.bin", 1, 2 * BS,        0644, 1500000200, 3 },
    { "/z.bin",          1, 5 * BS,        0644, 1500000300, 4 },
};
#define NFILES (sizeof(g_files) / sizeof(g_files[0]))

static void real_of(char *out, size_t n, const struct tfile *t)
{
    snprintf(out, n, "%s/d%u%s", g_root, t->drive, t->vpath);
}

/* Build the array: config, markers, files, parity, content file. */
static void build_array(void)
{
    remove_array();
    snprintf(g_root, sizeof(g_root), "/tmp/lr_test_rebuild_XXXXXX");
    if (!mkdtemp(g_root)) { perror("mkdtemp"); exit(1); }
    char p[PATH_MAX];
    const char *dirs[] = { "d0", "d1", "content", "mnt", "d1/sub", "d1/sub/deep" };
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        path_in(p, sizeof(p), dirs[i]);
        mkdir(p, 0755);
    }
    path_in(g_conf, sizeof(g_conf), "test.conf");
    FILE *cf = fopen(g_conf, "w");
    fprintf(cf, "data d0 %s/d0\ndata d1 %s/d1\nparity 1 %s/parity1\n"
                "content %s/content/lr.content\nmountpoint %s/mnt\n"
                "blocksize 4\nplacement roundrobin\n",
            g_root, g_root, g_root, g_root, g_root);
    fclose(cf);

    lr_config *cfg = calloc(1, sizeof(*cfg));
    lr_state  *s   = calloc(1, sizeof(*s));
    if (!cfg || !s || config_load(g_conf, cfg) != 0 || state_init(s, cfg) != 0 ||
        metadata_load(s) != 0 || drive_new_array_id(s->array_id) != 0) {
        fprintf(stderr, "build_array: setup failed\n");
        exit(1);
    }
    for (unsigned d = 0; d < s->drive_count; d++)
        drive_write_marker(s, d);

    for (unsigned k = 0; k < NFILES; k++) {
        const struct tfile *t = &g_files[k];
        char real[PATH_MAX];
        real_of(real, sizeof(real), t);
        unsigned char *buf = malloc(t->size);
        fill(buf, t->size, t->seed);
        int fd = open(real, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || write(fd, buf, t->size) != (ssize_t)t->size) {
            perror(real);
            exit(1);
        }
        close(fd);
        free(buf);

        uint32_t blocks = (uint32_t)((t->size + BS - 1) / BS);
        lr_file *f = lr_file_new(s, t->drive, t->vpath);
        if (!f || strcmp(f->real_path, real) != 0) {
            fprintf(stderr, "build_array: lr_file_new\n");
            exit(1);
        }
        f->size             = (int64_t)t->size;
        f->block_count      = blocks;
        f->parity_pos_start = alloc_positions(&s->drives[t->drive].pos_alloc, blocks);
        f->mode             = S_IFREG | t->mode;
        f->mtime_sec        = t->mtime;
        f->uid              = getuid();
        f->gid              = getgid();
        state_insert_file(s, f);
    }
    for (unsigned d = 0; d < s->drive_count; d++)
        state_rebuild_pos_index(s, d);

    lr_parity_handle *ph = calloc(1, sizeof(*ph));
    if (parity_open(ph, &s->cfg, s->array_id, 0) != 0) {
        fprintf(stderr, "build_array: parity_open\n");
        exit(1);
    }
    s->parity       = ph;
    s->parity_valid = 1;
    uint32_t npos = 0;
    for (unsigned d = 0; d < s->drive_count; d++)
        if (s->drives[d].pos_alloc.next_free > npos)
            npos = s->drives[d].pos_alloc.next_free;
    void *fp;
    void **v = lr_alloc_vector((int)(s->drive_count + ph->levels), BS, &fp);
    for (uint32_t pos = 0; pos < npos; pos++)
        if (parity_update_position(s, pos, v, NULL) != 0) {
            fprintf(stderr, "build_array: parity at %u\n", pos);
            exit(1);
        }
    free(fp);
    parity_sync(ph);
    if (metadata_save(s) != 0) {
        fprintf(stderr, "build_array: metadata_save\n");
        exit(1);
    }
    /* An empty bitmap file, as a clean unmount leaves: nothing is out of
     * date.  (No file at all would mean that nothing is known.) */
    lr_journal j;
    char bm[PATH_MAX + 16];
    snprintf(bm, sizeof(bm), "%s.bitmap", s->cfg.content_paths[0]);
    if (journal_init(&j, s, 0, 1) != 0 || journal_set_bitmap_path(&j, bm) != 0 ||
        journal_save_bitmap(&j) != 0) {
        fprintf(stderr, "build_array: bitmap\n");
        exit(1);
    }
    journal_done(&j);
    parity_close(ph);
    free(ph);
    s->parity = NULL;
    state_done(s);
    free(s);
    free(cfg);
}

static int run_rebuild(const char *drive, int overwrite)
{
    char *argv[] = { "rebuild", "-c", g_conf, "-d", (char *)drive,
                     overwrite ? "-o" : NULL, NULL };
    return cmd_rebuild(overwrite ? 6 : 5, argv);
}

/* Is the real file of g_files[k] there with its contents? */
static int intact(unsigned k)
{
    const struct tfile *t = &g_files[k];
    char real[PATH_MAX];
    real_of(real, sizeof(real), t);
    struct stat st;
    if (stat(real, &st) != 0 || (size_t)st.st_size != t->size)
        return 0;
    unsigned char *want = malloc(t->size), *got = malloc(t->size);
    fill(want, t->size, t->seed);
    int fd = open(real, O_RDONLY);
    int ok = fd >= 0 && read(fd, got, t->size) == (ssize_t)t->size &&
             memcmp(want, got, t->size) == 0;
    if (fd >= 0)
        close(fd);
    free(want);
    free(got);
    return ok;
}

/* No temporary file of a rebuild left anywhere on drive d. */
static int no_temp_left(unsigned d)
{
    char cmd[PATH_MAX + 64];
    snprintf(cmd, sizeof(cmd), "find %s/d%u -name '.lr-rebuild*' | grep -q .",
             g_root, d);
    return system(cmd) != 0;
}

/* Lost files come back with their contents, mode and mtime, directories
 * included; files that are there are left alone. */
static void test_rebuild_restores(void)
{
    build_array();
    char p[PATH_MAX];
    real_of(p, sizeof(p), &g_files[0]); unlink(p);          /* /a.bin */
    real_of(p, sizeof(p), &g_files[1]); unlink(p);          /* /c.bin: partial block */
    ASSERT_INT_EQ(run_rebuild("d0", 0), 0);
    ASSERT(intact(0));
    ASSERT(intact(1));
    struct stat st;
    real_of(p, sizeof(p), &g_files[0]);
    ASSERT_INT_EQ(stat(p, &st), 0);
    ASSERT_INT_EQ((int)(st.st_mode & 07777), 0640);
    ASSERT_INT_EQ((long long)st.st_mtime, 1500000000LL);
    ASSERT(no_temp_left(0));

    /* A whole directory tree lost on d1. */
    path_in(p, sizeof(p), "d1/sub");
    nftw(p, rm_cb, 16, FTW_DEPTH | FTW_PHYS);
    ASSERT_INT_EQ(run_rebuild("d1", 0), 0);
    ASSERT(intact(2));
    ASSERT(intact(3));
    remove_array();
}

/* A file that is there is skipped unless -o is given; with -o it is
 * replaced by what parity holds. */
static void test_rebuild_present_and_overwrite(void)
{
    build_array();
    char p[PATH_MAX];
    real_of(p, sizeof(p), &g_files[3]);                     /* /z.bin on d1 */
    int fd = open(p, O_WRONLY);
    ASSERT(fd >= 0);
    ASSERT_INT_EQ((int)pwrite(fd, "XXXX", 4, BS + 7), 4);
    close(fd);
    ASSERT_INT_EQ(run_rebuild("d1", 0), 0);
    ASSERT(!intact(3));                                     /* left as it was */
    ASSERT_INT_EQ(run_rebuild("d1", 1), 0);
    ASSERT(intact(3));                                      /* parity's version */
    ASSERT(intact(2));
    ASSERT(no_temp_left(1));
    remove_array();
}

/* A position the bitmap file says is not current stops the file: the
 * rebuild fails (exit status 1), and with -o the file that is there is left
 * exactly as it was, with no temporary file behind. */
static void test_rebuild_stale_leaves_file(void)
{
    build_array();
    char p[PATH_MAX];

    /* Mark /z.bin's second position stale in the bitmap file, as an unmount
     * with a drive missing would. */
    lr_config *cfg = calloc(1, sizeof(*cfg));
    lr_state  *s   = calloc(1, sizeof(*s));
    ASSERT_INT_EQ(config_load(g_conf, cfg), 0);
    ASSERT_INT_EQ(state_init(s, cfg), 0);
    ASSERT_INT_EQ(metadata_load(s), 0);
    lr_file *z = state_find_file(s, "/z.bin");
    ASSERT(z != NULL);
    uint32_t zpos = z ? z->parity_pos_start + 1 : 0;
    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, s, 0, 1), 0);
    char bm[PATH_MAX + 16];
    snprintf(bm, sizeof(bm), "%s.bitmap", s->cfg.content_paths[0]);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, bm), 0);
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, zpos, 1);
    ASSERT_INT_EQ(journal_save_bitmap(&j), 0);
    journal_done(&j);
    state_done(s);
    free(s);
    free(cfg);

    real_of(p, sizeof(p), &g_files[3]);
    int fd = open(p, O_WRONLY);
    ASSERT(fd >= 0);
    ASSERT_INT_EQ((int)pwrite(fd, "YYYY", 4, 3), 4);
    close(fd);
    struct stat before;
    ASSERT_INT_EQ(stat(p, &before), 0);

    ASSERT_INT_EQ(run_rebuild("d1", 1), 1);
    struct stat after;
    ASSERT_INT_EQ(stat(p, &after), 0);
    ASSERT_INT_EQ((long long)after.st_ino, (long long)before.st_ino);   /* not replaced */
    ASSERT_INT_EQ((long long)after.st_size, (long long)before.st_size);
    char got[4];
    fd = open(p, O_RDONLY);
    ASSERT(fd >= 0);
    ASSERT_INT_EQ((int)pread(fd, got, 4, 3), 4);
    close(fd);
    ASSERT(memcmp(got, "YYYY", 4) == 0);
    ASSERT(no_temp_left(1));
    ASSERT(intact(2));                      /* the other file is still fine */

    /* Gone instead of changed: nothing is left in its place. */
    unlink(p);
    ASSERT_INT_EQ(run_rebuild("d1", 0), 1);
    ASSERT(access(p, F_OK) != 0);
    ASSERT(no_temp_left(1));
    remove_array();
}

/* Wrong usage is refused before anything is touched. */
static void test_rebuild_usage(void)
{
    build_array();
    ASSERT_INT_EQ(run_rebuild("nosuch", 0), 1);
    char *argv[] = { "rebuild", "-c", g_conf, NULL };
    ASSERT_INT_EQ(cmd_rebuild(3, argv), 1);                 /* no -d */
    remove_array();
}

int main(void)
{
    printf("test_rebuild\n");
    RUN(test_rebuild_restores);
    RUN(test_rebuild_present_and_overwrite);
    RUN(test_rebuild_stale_leaves_file);
    RUN(test_rebuild_usage);
    remove_array();
    REPORT();
}
