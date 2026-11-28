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

static void cleanup(void) { unlink(CONTENT_PATH); }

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
        snprintf(f->vpath,     PATH_MAX, "/foo.mkv");
        snprintf(f->real_path, PATH_MAX, "/tmp/foo.mkv");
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
        lr_dir *d = calloc(1, sizeof(lr_dir));
        snprintf(d->vpath, PATH_MAX, "/movies");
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
    FILE *raw = fopen(CONTENT_PATH, "w");
    ASSERT(raw != NULL);
    fprintf(raw, "file|d0|/short.txt|4096|0|1|1000000|500000000\n");
    fprintf(raw, "file|d0|/full.txt|4096|1|1|1000000|500000000|100600|7|8\n");
    fclose(raw);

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
        lr_symlink *sl = calloc(1, sizeof(lr_symlink));
        snprintf(sl->vpath,  PATH_MAX, "/link.txt");
        snprintf(sl->target, PATH_MAX, "/real.txt");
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
            snprintf(f->vpath,     PATH_MAX, "%s", names[i]);
            snprintf(f->real_path, PATH_MAX, "/tmp%s", names[i]);
            f->size             = 65536;
            f->parity_pos_start = (uint32_t)i;
            f->block_count      = 1;
            f->mode             = S_IFREG | 0600;
            state_insert_file(&s, f);
        }
        lr_dir *d = calloc(1, sizeof(lr_dir));
        snprintf(d->vpath, PATH_MAX, "/dir|one\ntwo");
        d->mode = S_IFDIR | 0750;
        state_insert_dir(&s, d);

        lr_symlink *sl = calloc(1, sizeof(lr_symlink));
        snprintf(sl->vpath,  PATH_MAX, "/l|nk");
        snprintf(sl->target, PATH_MAX, "tar|get\\x\ny");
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
        lr_symlink *sl = calloc(1, sizeof(lr_symlink));
        memcpy(sl->vpath,  vpath,  PATH_MAX);
        memcpy(sl->target, target, PATH_MAX);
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
    REPORT();
}
