#include "test_harness.h"
#include "metadata.h"
#include "state.h"
#include "config.h"
#include "alloc.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdint.h>

#define CONTENT_PATH "/tmp/lr_test_meta.content"

static void make_config(lr_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->block_size       = 65536;
    cfg->placement_policy = LR_PLACE_ROUNDROBIN;
    cfg->parity_threads   = 1;
    snprintf(cfg->drives[0].name, 64,       "d0");
    snprintf(cfg->drives[0].dir,  PATH_MAX, "/tmp");
    cfg->drive_count = 1;
    snprintf(cfg->content_paths[0], PATH_MAX, CONTENT_PATH);
    cfg->content_count = 1;
    snprintf(cfg->mountpoint, PATH_MAX, "/tmp/lr_test_mount");
}

#define CONTENT_PATH2 "/tmp/lr_test_meta.content2"

static void cleanup(void) { unlink(CONTENT_PATH); unlink(CONTENT_PATH2); }

/* CRC-32 as the content file footer uses it (IEEE, reflected). */
static uint32_t crc32_of(const char *p, size_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= (unsigned char)p[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return crc ^ 0xFFFFFFFFu;
}

/* Write a hand-made content file: body plus a matching footer. */
static void write_content(const char *path, const char *body)
{
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fputs(body, f);
    fprintf(f, "# crc32: %08X\n", crc32_of(body, strlen(body)));
    fclose(f);
}

/* Read a whole file into a malloc'd, NUL-terminated buffer. */
static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char *buf = malloc(1 << 20);
    *len = fread(buf, 1, (1 << 20) - 1, f);
    buf[*len] = '\0';
    fclose(f);
    return buf;
}

static void spit(const char *path, const char *buf, size_t len)
{
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fwrite(buf, 1, len, f);
    fclose(f);
}

static lr_file *mkfile(const char *vpath, uint32_t pos, uint32_t blocks)
{
    lr_file *f = calloc(1, sizeof(lr_file));
    char real[PATH_MAX + 8];
    snprintf(real, sizeof(real), "/tmp%s", vpath);
    f->vpath     = strdup(vpath);
    f->real_path = strdup(real);
    f->size             = (int64_t)blocks * 65536;
    f->parity_pos_start = pos;
    f->block_count      = blocks;
    f->mode             = S_IFREG | 0644;
    return f;
}

/* ------------------------------------------------------------------ */

/* No content file present → fresh start, empty state. */
static void test_fresh_start_no_file(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    ASSERT_INT_EQ(s.file_list.count, 0);
    ASSERT_INT_EQ(s.drives[0].pos_alloc.next_free, 0);
    state_done(&s);
}

/* Save a file and reload it; verify all 11 record fields survive. */
static void test_roundtrip_file(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        lr_file *f = calloc(1, sizeof(lr_file));
        f->vpath     = strdup("/foo.mkv");
        f->real_path = strdup("/tmp/foo.mkv");
        f->drive_idx        = 0;
        f->size             = 65536;
        f->parity_pos_start = 0;
        f->block_count      = 1;
        f->mtime_sec        = 1234567890;
        f->mtime_nsec       = 123456789;
        f->mode             = S_IFREG | 0644;
        f->uid              = 1001;
        f->gid              = 1002;
        state_insert_file(&s, f);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, 1);
        lr_file *f = state_find_file(&s, "/foo.mkv");
        ASSERT(f != NULL);
        ASSERT_INT_EQ(f->drive_idx,        0);
        ASSERT_INT_EQ(f->size,             65536);
        ASSERT_INT_EQ(f->parity_pos_start, 0);
        ASSERT_INT_EQ(f->block_count,      1);
        ASSERT_INT_EQ(f->mtime_sec,        1234567890);
        ASSERT_INT_EQ(f->mtime_nsec,       123456789);
        ASSERT_INT_EQ(f->mode,             (int)(S_IFREG | 0644));
        ASSERT_INT_EQ(f->uid,              1001);
        ASSERT_INT_EQ(f->gid,              1002);
        state_done(&s);
    }
    cleanup();
}

/* Save a dir and reload it; verify all dir fields survive. */
static void test_roundtrip_dir(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        lr_dir *d = lr_dir_new("/movies");
        d->mode       = S_IFDIR | 0755;
        d->uid        = 500;
        d->gid        = 501;
        d->mtime_sec  = 9999999;
        d->mtime_nsec = 42;
        state_insert_dir(&s, d);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        lr_dir *d = state_find_dir(&s, "/movies");
        ASSERT(d != NULL);
        ASSERT_INT_EQ(d->mode,       (int)(S_IFDIR | 0755));
        ASSERT_INT_EQ(d->uid,        500);
        ASSERT_INT_EQ(d->gid,        501);
        ASSERT_INT_EQ(d->mtime_sec,  9999999);
        ASSERT_INT_EQ(d->mtime_nsec, 42);
        state_done(&s);
    }
    cleanup();
}

/* A file record missing any of its 11 fields is skipped, not half-loaded. */
static void test_short_record_skipped(void)
{
    write_content(CONTENT_PATH,
                  "file|d0|/short.txt|4096|0|1|1000000|500000000\n"
                  "file|d0|/full.txt|4096|1|1|1000000|500000000|100600|7|8\n");

    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);

    ASSERT_INT_EQ(s.file_list.count, 1);
    ASSERT(state_find_file(&s, "/short.txt") == NULL);
    lr_file *f = state_find_file(&s, "/full.txt");
    ASSERT(f != NULL);
    if (f) {
        ASSERT_INT_EQ(f->mode, (int)(S_IFREG | 0600));
        ASSERT_INT_EQ(f->uid,  7);
        ASSERT_INT_EQ(f->gid,  8);
    }

    state_done(&s);
    cleanup();
}

/* Allocator state (next_free + free extents) survives a save/load round-trip. */
static void test_allocator_persisted(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        alloc_positions(&s.drives[0].pos_alloc, 10); /* next_free = 10 */
        free_positions(&s.drives[0].pos_alloc, 2, 2); /* extent [2,4) */
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        lr_pos_allocator *pa = &s.drives[0].pos_alloc;
        ASSERT_INT_EQ(pa->next_free,       10);
        ASSERT_INT_EQ(pa->ext_count,        1);
        ASSERT_INT_EQ(pa->extents[0].start, 2);
        ASSERT_INT_EQ(pa->extents[0].count, 2);
        state_done(&s);
    }
    cleanup();
}

/* Save a symlink and reload it; verify all 6 fields survive. */
static void test_roundtrip_symlink(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        lr_symlink *sl = lr_symlink_new("/link.txt", "/real.txt");
        sl->mtime_sec  = 1700000000;
        sl->mtime_nsec = 999999999;
        sl->uid        = 42;
        sl->gid        = 43;
        state_insert_symlink(&s, sl);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.symlink_list.count, 1);
        lr_symlink *sl = state_find_symlink(&s, "/link.txt");
        ASSERT(sl != NULL);
        ASSERT(strcmp(sl->target, "/real.txt") == 0);
        ASSERT_INT_EQ(sl->mtime_sec,  1700000000);
        ASSERT_INT_EQ(sl->mtime_nsec, 999999999);
        ASSERT_INT_EQ(sl->uid, 42);
        ASSERT_INT_EQ(sl->gid, 43);
        state_done(&s);
    }
    cleanup();
}

/* Names containing the record delimiters ('|', newline) or the escape
 * character survive a save/load round-trip, and the saved file keeps one
 * record per line. */
static void test_roundtrip_special_names(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    static const char *names[] = {
        "/a|b.txt", "/new\nline", "/back\\slash", "/lit\\n", "/lit\\p",
        "/trail\\", "/||\n\n\\\\",
    };
    const int n = (int)(sizeof(names) / sizeof(names[0]));

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        for (int i = 0; i < n; i++) {
            lr_file *f = calloc(1, sizeof(lr_file));
            char real[PATH_MAX + 8];
            snprintf(real, sizeof(real), "/tmp%s", names[i]);
            f->vpath     = strdup(names[i]);
            f->real_path = strdup(real);
            f->size             = 65536;
            f->parity_pos_start = (uint32_t)i;
            f->block_count      = 1;
            f->mode             = S_IFREG | 0600;
            state_insert_file(&s, f);
        }
        lr_dir *d = lr_dir_new("/dir|one\ntwo");
        d->mode = S_IFDIR | 0750;
        state_insert_dir(&s, d);

        lr_symlink *sl = lr_symlink_new("/l|nk", "tar|get\\x\ny");
        sl->uid = 7;
        state_insert_symlink(&s, sl);

        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* Every record is still exactly one line: header lines + n files +
     * 1 dir + 1 symlink + CRC footer. */
    {
        FILE *raw = fopen(CONTENT_PATH, "r");
        ASSERT(raw != NULL);
        int records = 0, c, at_line_start = 1;
        while ((c = fgetc(raw)) != EOF) {
            if (at_line_start && c != '#')
                records++;
            at_line_start = (c == '\n');
        }
        fclose(raw);
        ASSERT_INT_EQ(records, n + 2);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, n);
        for (int i = 0; i < n; i++) {
            lr_file *f = state_find_file(&s, names[i]);
            ASSERT(f != NULL);
            if (f) {
                ASSERT_INT_EQ(f->size,             65536);
                ASSERT_INT_EQ(f->parity_pos_start, i);
                ASSERT_INT_EQ(f->mode,             (int)(S_IFREG | 0600));
            }
        }
        ASSERT_INT_EQ(s.dir_list.count, 1);
        lr_dir *d = state_find_dir(&s, "/dir|one\ntwo");
        ASSERT(d != NULL);
        if (d)
            ASSERT_INT_EQ(d->mode, (int)(S_IFDIR | 0750));

        ASSERT_INT_EQ(s.symlink_list.count, 1);
        lr_symlink *sl = state_find_symlink(&s, "/l|nk");
        ASSERT(sl != NULL);
        if (sl) {
            ASSERT(strcmp(sl->target, "tar|get\\x\ny") == 0);
            ASSERT_INT_EQ(sl->uid, 7);
        }
        state_done(&s);
    }
    cleanup();
}

/* Records longer than PATH_MAX (long vpath + long symlink target) load intact. */
static void test_long_symlink_record(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    char vpath[PATH_MAX], target[PATH_MAX];
    memset(vpath, 'v', sizeof(vpath));   vpath[0] = '/';  vpath[PATH_MAX - 1] = '\0';
    memset(target, '|', sizeof(target)); target[PATH_MAX - 1] = '\0';

    {
        lr_state s; state_init(&s, &cfg);
        lr_symlink *sl = lr_symlink_new(vpath, target);
        sl->gid = 9;
        state_insert_symlink(&s, sl);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        lr_symlink *sl = state_find_symlink(&s, vpath);
        ASSERT(sl != NULL);
        if (sl) {
            ASSERT(strcmp(sl->target, target) == 0);
            ASSERT_INT_EQ(sl->gid, 9);
        }
        state_done(&s);
    }
    cleanup();
}

/* A content file that is cut short, or damaged, is refused: nothing of it
 * is loaded, and the caller must not go on to save over it. */
static void test_damaged_file_refused(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    {
        lr_state s; state_init(&s, &cfg);
        state_insert_file(&s, mkfile("/a", 0, 1));
        state_insert_file(&s, mkfile("/b", 1, 1));
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    size_t len;
    char *good = slurp(CONTENT_PATH, &len);
    ASSERT(good != NULL && len > 40);

    /* Cut short: the footer is gone. */
    spit(CONTENT_PATH, good, len - 20);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        ASSERT_INT_EQ(s.content_loaded, 0);
        state_done(&s);
    }

    /* One byte changed: the footer no longer matches. */
    char *bad = malloc(len);
    memcpy(bad, good, len);
    char *rec = strstr(bad, "file|d0|/a");
    ASSERT(rec != NULL);
    if (rec) rec[9] = 'z';
    spit(CONTENT_PATH, bad, len);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        state_done(&s);
    }

    /* Empty file (a save that died at the first byte). */
    spit(CONTENT_PATH, "", 0);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        state_done(&s);
    }

    /* The intact file still loads. */
    spit(CONTENT_PATH, good, len);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.content_loaded, 1);
        ASSERT_INT_EQ(s.file_list.count, 2);
        state_done(&s);
    }
    free(good); free(bad);
    cleanup();
}

/* With several content paths the newest intact copy is loaded, whichever
 * path it is on. */
static void test_newest_valid_copy_wins(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    snprintf(cfg.content_paths[1], PATH_MAX, CONTENT_PATH2);
    cfg.content_count = 2;

    size_t old_len, new_len;
    char *old_img, *new_img;
    {
        lr_state s; state_init(&s, &cfg);
        state_insert_file(&s, mkfile("/a", 0, 1));
        ASSERT_INT_EQ(metadata_save(&s), 0);
        old_img = slurp(CONTENT_PATH, &old_len);
        state_insert_file(&s, mkfile("/b", 1, 1));
        ASSERT_INT_EQ(metadata_save(&s), 0);
        new_img = slurp(CONTENT_PATH, &new_len);
        ASSERT(s.generation == 2);
        state_done(&s);
    }

    /* First path missed the last save. */
    spit(CONTENT_PATH, old_img, old_len);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, 2);
        ASSERT(s.generation == 2);
        state_done(&s);
    }

    /* First path damaged, second good. */
    spit(CONTENT_PATH, new_img, new_len / 2);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, 2);
        state_done(&s);
    }

    /* First path missing altogether, second good: not a new array. */
    unlink(CONTENT_PATH);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.content_loaded, 1);
        ASSERT_INT_EQ(s.file_list.count, 2);
        state_done(&s);
    }

    /* Newest copy damaged: the older intact one is better than nothing. */
    spit(CONTENT_PATH, old_img, old_len);
    spit(CONTENT_PATH2, new_img, new_len - 5);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, 1);
        ASSERT(s.generation == 1);
        state_done(&s);
    }

    /* A copy that exists but cannot be read (here: a directory) and no
     * other: refused, not taken for a new array. */
    unlink(CONTENT_PATH);
    unlink(CONTENT_PATH2);
    ASSERT_INT_EQ(mkdir(CONTENT_PATH2, 0755), 0);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        state_done(&s);
    }
    rmdir(CONTENT_PATH2);

    free(old_img); free(new_img);
    cleanup();
}

/* A save that cannot reach a path says so, and leaves the file that was
 * there untouched. */
static void test_save_failure_reported(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    lr_state s; state_init(&s, &cfg);
    state_insert_file(&s, mkfile("/a", 0, 1));
    ASSERT_INT_EQ(metadata_save(&s), 0);

    size_t len;
    char *before = slurp(CONTENT_PATH, &len);

    /* Second path in a directory that does not exist. */
    snprintf(s.cfg.content_paths[1], PATH_MAX, "/tmp/lr_no_such_dir/content");
    s.cfg.content_count = 2;
    ASSERT_INT_EQ(metadata_save(&s), 1);                /* some, not all */

    /* Only the bad path. */
    snprintf(s.cfg.content_paths[0], PATH_MAX, "/tmp/lr_no_such_dir/content");
    s.cfg.content_count = 1;
    state_insert_file(&s, mkfile("/b", 1, 1));
    ASSERT_INT_EQ(metadata_save(&s), -1);

    /* The good path was rewritten by the partial save and not since. */
    size_t len2;
    char *after = slurp(CONTENT_PATH, &len2);
    ASSERT(after != NULL && strstr(after, "/a") != NULL &&
           strstr(after, "/b") == NULL);
    ASSERT(access(CONTENT_PATH ".tmp", F_OK) != 0);     /* no temp left */

    free(before); free(after);
    state_done(&s);
    cleanup();
}

/* The block size an array was created with cannot be changed. */
static void test_blocksize_mismatch_refused(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    {
        lr_state s; state_init(&s, &cfg);
        state_insert_file(&s, mkfile("/a", 0, 1));
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    cfg.block_size = 131072;
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        state_done(&s);
    }
    cleanup();
}

/* Records for a drive the config no longer has are not dropped quietly. */
static void test_unknown_drive_refused(void)
{
    cleanup();
    write_content(CONTENT_PATH,
                  "# blocksize: 65536\n"
                  "file|d0|/here|65536|0|1|1|0|100644|0|0\n"
                  "file|gone|/lost|65536|0|1|1|0|100644|0|0\n");
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), -1);
    state_done(&s);

    /* A newer format than this build knows is refused too. */
    write_content(CONTENT_PATH, "# version: 99\n");
    state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), -1);
    state_done(&s);
    cleanup();
}

/* A file whose path in its drive's directory would not fit in PATH_MAX
 * cannot be reached there (a cut-short path names another file): the mount
 * is refused.  One that just fits loads. */
static void test_unreachable_real_path_refused(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);           /* drive d0 at "/tmp/" */
    char *body = malloc(2 * PATH_MAX);
    for (int fits = 0; fits <= 1; fits++) {
        /* "/tmp/" + name: PATH_MAX bytes with its NUL, or one fewer */
        size_t name_len = PATH_MAX - 5 - (fits ? 1 : 0);
        char  *name = malloc(name_len + 1);
        memset(name, 'n', name_len);
        name[name_len] = '\0';
        snprintf(body, 2 * PATH_MAX,
                 "# blocksize: 65536\nfile|d0|/%s|65536|0|1|1|0|100644|0|0\n",
                 name);
        write_content(CONTENT_PATH, body);
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), fits ? 0 : -1);
        if (fits) {
            char *vpath = malloc(name_len + 2);
            vpath[0] = '/';
            memcpy(vpath + 1, name, name_len + 1);
            ASSERT(state_find_file(&s, vpath) != NULL);
            free(vpath);
        }
        state_done(&s);
        free(name);
    }
    free(body);
    cleanup();
}

/* A drive's place among the data lines fixes its weight in parity: the
 * loader notices when a drive that holds data has moved. */
static void test_drive_order_change_detected(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    snprintf(cfg.drives[1].name, 64, "d1");
    snprintf(cfg.drives[1].dir, PATH_MAX, "/tmp");
    snprintf(cfg.drives[2].name, 64, "d2");
    snprintf(cfg.drives[2].dir, PATH_MAX, "/tmp");
    cfg.drive_count = 3;
    {
        lr_state s; state_init(&s, &cfg);
        lr_file *f = mkfile("/a", 0, 2); f->drive_idx = 0;
        state_insert_file(&s, f);
        f = mkfile("/b", 0, 2); f->drive_idx = 1;
        state_insert_file(&s, f);
        s.drives[0].pos_alloc.next_free = 2;
        s.drives[1].pos_alloc.next_free = 2;   /* d2 holds nothing */
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* Same order, and a drive appended: fine. */
    lr_config c2 = cfg;
    snprintf(c2.drives[3].name, 64, "d3");
    snprintf(c2.drives[3].dir, PATH_MAX, "/tmp");
    c2.drive_count = 4;
    {
        lr_state s; state_init(&s, &c2);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.drive_order_changed, 0);
        state_done(&s);
    }

    /* The empty last drive removed: fine. */
    c2 = cfg;
    c2.drive_count = 2;
    {
        lr_state s; state_init(&s, &c2);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.drive_order_changed, 0);
        state_done(&s);
    }

    /* Two drives that hold data swapped: parity no longer matches. */
    c2 = cfg;
    snprintf(c2.drives[0].name, 64, "d1");
    snprintf(c2.drives[1].name, 64, "d0");
    {
        lr_state s; state_init(&s, &c2);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.drive_order_changed, 1);
        state_done(&s);
    }

    /* A drive inserted ahead of one that holds data: same. */
    c2 = cfg;
    snprintf(c2.drives[0].name, 64, "new");
    snprintf(c2.drives[1].name, 64, "d0");
    snprintf(c2.drives[2].name, 64, "d1");
    snprintf(c2.drives[3].name, 64, "d2");
    snprintf(c2.drives[3].dir, PATH_MAX, "/tmp");
    c2.drive_count = 4;
    {
        lr_state s; state_init(&s, &c2);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.drive_order_changed, 1);
        state_done(&s);
    }
    cleanup();
}

/* Which parity levels are in use survives a save and load. */
static void test_parity_levels_persisted(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    cfg.parity_levels = 3;
    {
        lr_state s; state_init(&s, &cfg);
        s.parity_valid = 0x5;
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ((int)s.parity_valid, 0x5);
        ASSERT_INT_EQ((int)s.parity_known, 3);
        state_done(&s);
    }
    /* A file that says nothing about parity: all configured levels. */
    write_content(CONTENT_PATH, "# blocksize: 65536\n");
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ((int)s.parity_valid, 0x7);
        ASSERT_INT_EQ((int)s.parity_known, 3);
        state_done(&s);
    }
    cleanup();
}

/* A file with no blocks holds no positions: its stale start does not move
 * the high-water mark (the positions below it would be lost), and is
 * cleared. */
static void test_empty_file_start_ignored(void)
{
    write_content(CONTENT_PATH,
                  "# drive_next_free: d0 4\n"
                  "file|d0|/a|262144|0|4|1000000|0|100644|0|0\n"
                  "file|d0|/empty|0|100|0|1000000|0|100644|0|0\n");
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    ASSERT_INT_EQ(s.drives[0].pos_alloc.next_free, 4);
    lr_file *e = state_find_file(&s, "/empty");
    ASSERT(e != NULL);
    if (e)
        ASSERT_INT_EQ(e->parity_pos_start, 0);
    ASSERT_INT_EQ(s.recover_dirty_count, 0);
    state_done(&s);
    cleanup();
}

/* A record whose block count does not match its size is not extended from
 * its stored start (that would take positions another file holds): it gets
 * a range of its own, and both ranges are recorded as suspect. */
static void test_mismatched_record_replaced(void)
{
    write_content(CONTENT_PATH,
                  "# drive_next_free: d0 8\n"
                  "file|d0|/a|131072|0|2|1000000|0|100644|0|0\n"
                  "file|d0|/b|196608|2|1|1000000|0|100644|0|0\n"
                  "file|d0|/c|131072|3|2|1000000|0|100644|0|0\n");
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    lr_file *b = state_find_file(&s, "/b");
    lr_file *c = state_find_file(&s, "/c");
    ASSERT(b != NULL && c != NULL);
    if (b && c) {
        ASSERT_INT_EQ(b->block_count, 3);
        ASSERT(b->parity_pos_start >= c->parity_pos_start + c->block_count ||
               b->parity_pos_start + b->block_count <= c->parity_pos_start);
        ASSERT(state_find_file_at_pos(&s, 0, b->parity_pos_start) == b);
        ASSERT(state_find_file_at_pos(&s, 0, 3) == c);
    }
    ASSERT_INT_EQ(s.recover_dirty_count, 2);
    ASSERT_INT_EQ(s.recover_dirty[0].start, 2);       /* the stored range */
    ASSERT_INT_EQ(s.recover_dirty[0].count, 1);
    if (b) {
        ASSERT_INT_EQ(s.recover_dirty[1].start, b->parity_pos_start);
        ASSERT_INT_EQ(s.recover_dirty[1].count, 3);
    }
    state_done(&s);
    cleanup();
}

int main(void)
{
    printf("test_metadata\n");
    RUN(test_fresh_start_no_file);
    RUN(test_roundtrip_file);
    RUN(test_roundtrip_dir);
    RUN(test_roundtrip_symlink);
    RUN(test_short_record_skipped);
    RUN(test_roundtrip_special_names);
    RUN(test_long_symlink_record);
    RUN(test_allocator_persisted);
    RUN(test_damaged_file_refused);
    RUN(test_newest_valid_copy_wins);
    RUN(test_save_failure_reported);
    RUN(test_blocksize_mismatch_refused);
    RUN(test_unknown_drive_refused);
    RUN(test_unreachable_real_path_refused);
    RUN(test_drive_order_change_detected);
    RUN(test_parity_levels_persisted);
    RUN(test_empty_file_start_ignored);
    RUN(test_mismatched_record_replaced);
    REPORT();
}
