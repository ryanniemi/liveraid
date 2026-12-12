#define _XOPEN_SOURCE 700
#include "test_harness.h"
#include "intent.h"
#include "metadata.h"
#include "state.h"
#include "config.h"
#include "alloc.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <ftw.h>
#include <sys/stat.h>

#define BS 65536u

static char g_root[64];
static char g_log[PATH_MAX];
static lr_config g_cfg;
static lr_state  g_s;       /* too large for the stack */

static int rm_cb(const char *p, const struct stat *st, int flag, struct FTW *f)
{
    (void)st; (void)flag; (void)f;
    return remove(p);
}

static void fixture(void)
{
    snprintf(g_root, sizeof(g_root), "/tmp/lr_test_intent_XXXXXX");
    if (!mkdtemp(g_root)) { perror("mkdtemp"); exit(1); }

    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.block_size       = BS;
    g_cfg.placement_policy = LR_PLACE_ROUNDROBIN;
    g_cfg.parity_threads   = 1;
    for (unsigned d = 0; d < 2; d++) {
        snprintf(g_cfg.drives[d].name, 64, "d%u", d);
        snprintf(g_cfg.drives[d].dir, PATH_MAX, "%s/d%u/", g_root, d);
        mkdir(g_cfg.drives[d].dir, 0755);
    }
    g_cfg.drive_count = 2;
    snprintf(g_cfg.content_paths[0], PATH_MAX, "%s/content", g_root);
    g_cfg.content_count = 1;
    snprintf(g_log, sizeof(g_log), "%s/content.log", g_root);
}

static void fixture_remove(void)
{
    nftw(g_root, rm_cb, 16, FTW_DEPTH | FTW_PHYS);
}

/* A file record on drive d; with real_bytes >= 0 its real file is created
 * with that many bytes. */
static lr_file *mkfile(lr_state *s, unsigned d, const char *vpath,
                       uint32_t pos, uint32_t blocks, int64_t size,
                       int64_t real_bytes)
{
    lr_file *f = lr_file_new(s, d, vpath);
    f->size             = size;
    f->parity_pos_start = pos;
    f->block_count      = blocks;
    f->mode             = S_IFREG | 0644;
    if (real_bytes >= 0) {
        int fd = open(f->real_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || ftruncate(fd, real_bytes) != 0) { perror("real file"); exit(1); }
        close(fd);
    }
    return f;
}

/* The drive of the dirty range that holds pos, or -2 if none does (-1 is
 * LR_ALL_DRIVES). */
static int dirty_drive(const lr_state *s, uint32_t pos)
{
    for (unsigned i = 0; i < s->recover_dirty_count; i++)
        if (pos >= s->recover_dirty[i].start &&
            pos <  s->recover_dirty[i].start + s->recover_dirty[i].count)
            return (int)s->recover_dirty[i].drive;
    return -2;
}

static int dirty_has(const lr_state *s, uint32_t pos)
{
    for (unsigned i = 0; i < s->recover_dirty_count; i++)
        if (pos >= s->recover_dirty[i].start &&
            pos <  s->recover_dirty[i].start + s->recover_dirty[i].count)
            return 1;
    return 0;
}

/* Save a base state (one file /keep on d0 at 0..1, one /gone on d1 at 0..2,
 * a symlink /oldlink) and start a log on top of it.  Leaves g_s live. */
static void base_state(void)
{
    state_init(&g_s, &g_cfg);
    state_insert_file(&g_s, mkfile(&g_s, 0, "/keep", 0, 2, 2 * BS, 2 * BS));
    state_insert_file(&g_s, mkfile(&g_s, 1, "/gone", 0, 3, 3 * BS, 3 * BS));
    lr_symlink *sl = lr_symlink_new("/oldlink", "keep");
    state_insert_symlink(&g_s, sl);
    g_s.drives[0].pos_alloc.next_free = 2;
    g_s.drives[1].pos_alloc.next_free = 3;
    if (metadata_save(&g_s) != 0) { fprintf(stderr, "save\n"); exit(1); }
    if (intent_open(&g_s, g_log) != 0) { fprintf(stderr, "intent_open\n"); exit(1); }
}

/* "Crash": drop the in-memory state without saving, leave the log. */
static void crash(void)
{
    intent_close(&g_s, 0);
    state_done(&g_s);
}

/* ------------------------------------------------------------------ */

/* No log: nothing to do, and nothing reported. */
static void test_no_log_is_clean(void)
{
    fixture();
    state_init(&g_s, &g_cfg);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.found, 0);
    ASSERT_INT_EQ(g_s.recover_dirty_count, 0);
    state_done(&g_s);
    fixture_remove();
}

/* Everything logged after the last save is there after a crash. */
static void test_replay(void)
{
    fixture();
    base_state();

    /* create /new on d0 at 2..4, with its real file */
    lr_file *f = mkfile(&g_s, 0, "/new", 2, 3, 3 * BS, 3 * BS);
    state_insert_file(&g_s, f);
    intent_log_file(&g_s, f);

    /* mkdir /dir, symlink /dir/l, rename /keep -> /dir/kept */
    lr_dir *d = lr_dir_new("/dir");
    d->mode = S_IFDIR | 0750;
    state_insert_dir(&g_s, d);
    intent_log_dir(&g_s, d);

    lr_symlink *sl = lr_symlink_new("/dir/l|nk", "a\nb");
    state_insert_symlink(&g_s, sl);
    intent_log_symlink(&g_s, sl);

    char from[PATH_MAX + 16], to[PATH_MAX + 16];
    snprintf(from, sizeof(from), "%skeep", g_cfg.drives[0].dir);
    snprintf(to, sizeof(to), "%sdir", g_cfg.drives[0].dir);
    mkdir(to, 0755);
    snprintf(to, sizeof(to), "%sdir/kept", g_cfg.drives[0].dir);
    ASSERT_INT_EQ(rename(from, to), 0);
    intent_log_rename(&g_s, "/keep", "/dir/kept");

    /* unlink /gone and /oldlink */
    intent_log_unlink(&g_s, "/gone");
    intent_log_unlink(&g_s, "/oldlink");
    ASSERT_INT_EQ(intent_sync(&g_s), 0);
    /* Inode numbers: the saved content file has next_ino 5 (/keep, /gone
     * and /oldlink hold 2 to 4); what was made since got 5 to 7. */
    uint64_t keep_ino = state_find_file(&g_s, "/keep")->ino;
    ASSERT(f->ino == 5 && d->ino == 6 && sl->ino == 7);
    crash();

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    ASSERT(state_find_file(&g_s, "/keep") != NULL);     /* the saved state */
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.found, 1);
    ASSERT_INT_EQ(r.replayed, 1);
    ASSERT_INT_EQ(r.records, 6);
    ASSERT_INT_EQ(r.torn, 0);
    ASSERT_INT_EQ(r.resized, 0);

    ASSERT(state_find_file(&g_s, "/keep") == NULL);
    ASSERT(state_find_file(&g_s, "/gone") == NULL);
    ASSERT(state_find_symlink(&g_s, "/oldlink") == NULL);
    lr_file *k = state_find_file(&g_s, "/dir/kept");
    ASSERT(k != NULL);
    ASSERT(strcmp(k->real_path, to) == 0);
    ASSERT_INT_EQ(k->parity_pos_start, 0);
    lr_file *n = state_find_file(&g_s, "/new");
    ASSERT(n != NULL);
    ASSERT_INT_EQ(n->parity_pos_start, 2);
    ASSERT_INT_EQ(n->block_count, 3);
    lr_dir *dd = state_find_dir(&g_s, "/dir");
    ASSERT(dd != NULL);
    ASSERT_INT_EQ(dd->mode, (int)(S_IFDIR | 0750));
    lr_symlink *l = state_find_symlink(&g_s, "/dir/l|nk");
    ASSERT(l != NULL);
    ASSERT(strcmp(l->target, "a\nb") == 0);

    /* Every record has the number it had, and the next is past them all. */
    ASSERT(k->ino == keep_ino && n->ino == 5 && dd->ino == 6 && l->ino == 7);
    ASSERT_INT_EQ(g_s.next_ino, 8);

    /* Parity is suspect where a file appeared or went away. */
    ASSERT(dirty_has(&g_s, 2) && dirty_has(&g_s, 4));   /* /new */
    ASSERT(dirty_has(&g_s, 0));                         /* /gone was at 0..2 on d1 */

    /* Allocators follow the records: d0 holds 0..4, d1 nothing. */
    ASSERT_INT_EQ(g_s.drives[0].pos_alloc.next_free, 5);
    ASSERT_INT_EQ(g_s.drives[0].pos_alloc.ext_count, 0);
    ASSERT_INT_EQ(g_s.drives[1].pos_alloc.next_free, 0);
    ASSERT_INT_EQ(alloc_positions(&g_s.drives[1].pos_alloc, 2), 0);

    state_done(&g_s);
    fixture_remove();
}

/* A directory rename moves everything below it; what was at the
 * destination is replaced. */
static void test_replay_tree_rename(void)
{
    fixture();
    state_init(&g_s, &g_cfg);
    state_insert_file(&g_s, mkfile(&g_s, 0, "/a/x", 0, 1, BS, -1));
    state_insert_file(&g_s, mkfile(&g_s, 1, "/a/sub/y", 0, 1, BS, -1));
    state_insert_file(&g_s, mkfile(&g_s, 0, "/ab", 1, 1, BS, -1));   /* not under /a */
    lr_dir *d = lr_dir_new("/a/sub");
    d->mode = S_IFDIR | 0700;
    state_insert_dir(&g_s, d);
    d = lr_dir_new("/b");                               /* empty dir at the destination */
    d->mode = S_IFDIR | 0711;
    state_insert_dir(&g_s, d);
    ASSERT_INT_EQ(metadata_save(&g_s), 0);
    ASSERT_INT_EQ(intent_open(&g_s, g_log), 0);
    intent_log_rename(&g_s, "/a", "/b");
    crash();

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.records, 1);
    ASSERT(state_find_file(&g_s, "/b/x") != NULL);
    ASSERT(state_find_file(&g_s, "/b/sub/y") != NULL);
    ASSERT(state_find_file(&g_s, "/a/x") == NULL);
    ASSERT(state_find_file(&g_s, "/ab") != NULL);
    ASSERT(state_find_dir(&g_s, "/b/sub") != NULL);
    ASSERT(state_find_dir(&g_s, "/b") == NULL);         /* the replaced one is gone */
    lr_file *y = state_find_file(&g_s, "/b/sub/y");
    char want[PATH_MAX + 16];
    snprintf(want, sizeof(want), "%sb/sub/y", g_cfg.drives[1].dir);
    ASSERT(y && strcmp(y->real_path, want) == 0);
    state_done(&g_s);
    fixture_remove();
}

/* An append cut short by the crash, or a damaged line: everything before it
 * is applied, nothing from it on. */
static void test_torn_tail(void)
{
    fixture();
    base_state();
    intent_log_unlink(&g_s, "/gone");
    crash();

    int fd = open(g_log, O_WRONLY | O_APPEND);
    const char *junk = "unlink|/keep|00000000\nunlink|/oldlink";   /* bad CRC, then torn */
    ASSERT(write(fd, junk, strlen(junk)) == (ssize_t)strlen(junk));
    close(fd);

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.records, 1);
    ASSERT_INT_EQ(r.torn, 1);
    ASSERT(state_find_file(&g_s, "/gone") == NULL);
    ASSERT(state_find_file(&g_s, "/keep") != NULL);
    ASSERT(state_find_symlink(&g_s, "/oldlink") != NULL);
    state_done(&g_s);
    fixture_remove();
}

/* A log older than the content file (the crash came between the save and
 * the reset) is not applied a second time. */
static void test_stale_log_not_replayed(void)
{
    fixture();
    base_state();
    intent_log_unlink(&g_s, "/gone");
    lr_file_free(state_remove_file(&g_s, "/gone"));
    ASSERT_INT_EQ(metadata_save(&g_s), 0);              /* saved; log not reset */
    state_insert_file(&g_s, mkfile(&g_s, 1, "/gone", 0, 1, BS, BS));  /* a new /gone */
    ASSERT_INT_EQ(metadata_save(&g_s), 0);
    crash();

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.found, 1);
    ASSERT_INT_EQ(r.replayed, 0);
    ASSERT(state_find_file(&g_s, "/gone") != NULL);     /* not unlinked again */
    state_done(&g_s);
    fixture_remove();
}

/* After a crash each record is made to agree with its real file. */
static void test_sizes_reconciled(void)
{
    fixture();
    state_init(&g_s, &g_cfg);
    /* grew within its last block; grew by whole blocks; shrank; unchanged;
     * and one whose drive is away (no real file). */
    state_insert_file(&g_s, mkfile(&g_s, 0, "/tail",  0, 1, 100,      5000));
    state_insert_file(&g_s, mkfile(&g_s, 0, "/grew",  1, 1, BS,       3 * BS + 1));
    state_insert_file(&g_s, mkfile(&g_s, 0, "/after", 2, 1, BS,       BS));
    state_insert_file(&g_s, mkfile(&g_s, 1, "/cut",   0, 4, 4 * BS,   BS + 10));
    state_insert_file(&g_s, mkfile(&g_s, 1, "/away",  4, 2, 2 * BS,   -1));
    g_s.drives[0].pos_alloc.next_free = 3;
    g_s.drives[1].pos_alloc.next_free = 6;
    ASSERT_INT_EQ(metadata_save(&g_s), 0);
    ASSERT_INT_EQ(intent_open(&g_s, g_log), 0);
    crash();

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.found, 1);
    ASSERT_INT_EQ(r.resized, 3);

    lr_file *f = state_find_file(&g_s, "/tail");
    ASSERT(f && f->size == 5000 && f->block_count == 1 && f->parity_pos_start == 0);
    ASSERT(dirty_has(&g_s, 0));

    f = state_find_file(&g_s, "/cut");
    ASSERT(f && f->size == BS + 10 && f->block_count == 2 && f->parity_pos_start == 0);
    ASSERT(dirty_has(&g_s, 1) && dirty_has(&g_s, 3));   /* cut block and freed tail */

    f = state_find_file(&g_s, "/away");
    ASSERT(f && f->size == 2 * BS && f->block_count == 2 &&
           f->parity_pos_start == 4);                   /* left alone */

    /* /grew needs 4 positions and sat between two files: it is moved, and
     * both its old place and its new one are suspect. */
    f = state_find_file(&g_s, "/grew");
    ASSERT(f && f->size == 3 * BS + 1 && f->block_count == 4);
    ASSERT(f->parity_pos_start >= 3);
    ASSERT(dirty_has(&g_s, f->parity_pos_start) &&
           dirty_has(&g_s, f->parity_pos_start + 3));
    lr_file *a = state_find_file(&g_s, "/after");
    ASSERT(a && a->parity_pos_start == 2 && a->block_count == 1);

    /* No two files on a drive share a position, and the allocator hands
     * out nothing that is in use. */
    uint32_t p = alloc_positions(&g_s.drives[0].pos_alloc, 1);
    ASSERT(p == 1);                                     /* /grew's old place */
    p = alloc_positions(&g_s.drives[1].pos_alloc, 2);
    ASSERT(p == 2);                                     /* /cut's freed tail */

    state_done(&g_s);
    fixture_remove();
}

/* The reset empties the log; a clean close removes it. */
static void test_reset_and_close(void)
{
    fixture();
    base_state();
    intent_log_unlink(&g_s, "/gone");
    lr_file_free(state_remove_file(&g_s, "/gone"));
    ASSERT_INT_EQ(metadata_save(&g_s), 0);
    ASSERT_INT_EQ(intent_reset(&g_s), 0);
    crash();

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.found, 1);
    ASSERT_INT_EQ(r.replayed, 1);
    ASSERT_INT_EQ(r.records, 0);

    ASSERT_INT_EQ(intent_open(&g_s, g_log), 0);
    intent_close(&g_s, 1);
    ASSERT(access(g_log, F_OK) != 0);
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.found, 0);

    /* Without a log the calls are harmless. */
    intent_log_unlink(&g_s, "/x");
    ASSERT_INT_EQ(intent_sync(&g_s), 0);
    ASSERT_INT_EQ(intent_reset(&g_s), 0);
    intent_close(&g_s, 1);

    state_done(&g_s);
    fixture_remove();
}

/* A checkpoint as journal_checkpoint takes it, without a journal: build
 * the image and put the marker in, then write it unless told not to.
 * Returns the marker's offset. */
static off_t checkpoint(int write_it, uint64_t *gen)
{
    char  *img = NULL;
    size_t len = 0;
    metadata_save_lock();
    if (metadata_build(&g_s, &img, &len) != 0) { fprintf(stderr, "build\n"); exit(1); }
    *gen = g_s.generation;
    off_t mark = intent_mark(&g_s);
    if (write_it && metadata_write(&g_s, img, len) != 0) { fprintf(stderr, "write\n"); exit(1); }
    metadata_save_unlock();
    free(img);
    return mark;
}

/* Move /keep's real file and record to /moved, logging it. */
static void move_keep(void)
{
    char from[PATH_MAX + 16], to[PATH_MAX + 16];
    snprintf(from, sizeof(from), "%skeep", g_cfg.drives[0].dir);
    snprintf(to, sizeof(to), "%smoved", g_cfg.drives[0].dir);
    ASSERT_INT_EQ(rename(from, to), 0);
    state_rename_tree(&g_s, "/keep", "/moved");
    intent_log_rename(&g_s, "/keep", "/moved");
}

/* The content file of a checkpoint was written but the crash came before
 * the log was cut back: only what follows the marker is applied.  Applying
 * the rename before it again would move the new /keep over /moved. */
static void test_replay_after_marker(void)
{
    fixture();
    base_state();
    move_keep();                                        /* before the marker */
    uint64_t gen;
    ASSERT(checkpoint(1, &gen) > 0);

    lr_file *f = mkfile(&g_s, 0, "/keep", 5, 1, BS, BS);   /* after it */
    state_insert_file(&g_s, f);
    intent_log_file(&g_s, f);
    intent_log_dirty(&g_s, 40, 3, 1);
    crash();

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    ASSERT_INT_EQ(g_s.generation, gen);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.replayed, 1);
    ASSERT_INT_EQ(r.records, 1);
    ASSERT_INT_EQ(r.dirty, 1);
    ASSERT(state_find_file(&g_s, "/moved") != NULL);
    lr_file *k = state_find_file(&g_s, "/keep");
    ASSERT(k != NULL && k->parity_pos_start == 5);
    ASSERT(dirty_has(&g_s, 40) && dirty_has(&g_s, 42) && !dirty_has(&g_s, 43));
    ASSERT_INT_EQ(dirty_drive(&g_s, 40), 1);       /* the drive comes back */
    ASSERT_INT_EQ(r.other_boot, 0);                 /* this boot's log */
    state_done(&g_s);
    fixture_remove();
}

/* A checkpoint whose content file never reached the disk: the log goes on
 * past its marker, and everything since the content file that is there is
 * applied, on both sides of the marker. */
static void test_replay_across_unwritten_marker(void)
{
    fixture();
    base_state();
    move_keep();
    uint64_t gen;
    ASSERT(checkpoint(0, &gen) > 0);                    /* not written */
    lr_file_free(state_remove_file(&g_s, "/moved"));
    intent_log_unlink(&g_s, "/moved");
    crash();

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    ASSERT(g_s.generation < gen);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.records, 2);
    ASSERT(state_find_file(&g_s, "/keep") == NULL);
    ASSERT(state_find_file(&g_s, "/moved") == NULL);
    state_done(&g_s);
    fixture_remove();
}

/* Cutting the log back keeps what was appended after the marker, both
 * before the cut and while it ran, and appends go on to the new file. */
static void test_compact_keeps_later_records(void)
{
    fixture();
    base_state();
    move_keep();
    uint64_t gen;
    off_t mark = checkpoint(1, &gen);
    ASSERT(mark > 0);
    intent_log_dirty(&g_s, 7, 1, LR_ALL_DRIVES);        /* after the marker */
    ASSERT_INT_EQ(intent_compact(&g_s, mark, gen), 0);
    intent_log_unlink(&g_s, "/oldlink");                /* after the cut */
    ASSERT_INT_EQ(intent_sync(&g_s), 0);

    /* The file: a header for the new generation, then the two records. */
    char buf[4096];
    int fd = open(g_log, O_RDONLY);
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    ASSERT(n > 0);
    buf[n] = '\0';
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "# generation: %llu\n", (unsigned long long)gen);
    ASSERT(strstr(buf, hdr) != NULL);
    ASSERT(strstr(buf, "rename|") == NULL);
    ASSERT(strstr(buf, "gen|") == NULL);
    ASSERT(strstr(buf, "dirty|7|1|") != NULL);
    ASSERT(strstr(buf, "unlink|/oldlink|") != NULL);
    crash();

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.records, 1);
    ASSERT_INT_EQ(r.dirty, 1);
    ASSERT(state_find_file(&g_s, "/moved") != NULL);
    ASSERT(state_find_symlink(&g_s, "/oldlink") == NULL);
    ASSERT(dirty_has(&g_s, 7));
    state_done(&g_s);
    fixture_remove();
}

/* Directories to remove from a drive that is back: logged and replayed,
 * and dropped by a later record that wants the path again. */
static void test_replay_gone(void)
{
    fixture();
    base_state();
    ASSERT_INT_EQ(state_add_gone(&g_s, "/away", 1), 0);
    intent_log_gone(&g_s, "/away", 1);
    ASSERT_INT_EQ(state_add_gone(&g_s, "/back", 1), 0);
    intent_log_gone(&g_s, "/back", 1);
    lr_dir *d = lr_dir_new("/back");
    d->mode = S_IFDIR | 0755;
    state_insert_dir(&g_s, d);           /* wanted again */
    intent_log_dir(&g_s, d);
    ASSERT_INT_EQ(g_s.gone_count, 1);
    ASSERT_INT_EQ(intent_sync(&g_s), 0);
    crash();

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    ASSERT_INT_EQ(g_s.gone_count, 0);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(g_s.gone_count, 1);
    ASSERT(strcmp(g_s.gone[0].vpath, "/away") == 0 && g_s.gone[0].drive == 1);
    ASSERT(state_find_dir(&g_s, "/back") != NULL);
    state_done(&g_s);
    fixture_remove();
}

/* A log left by another boot of the machine says so (its last records may
 * be missing); so does one whose header has no boot line. */
static void test_other_boot(void)
{
    fixture();
    base_state();
    intent_log_dirty(&g_s, 9, 2, 0);
    intent_log_dirty(&g_s, 20, 1, LR_ALL_DRIVES);
    ASSERT_INT_EQ(intent_sync(&g_s), 0);
    crash();

    /* Rewrite the boot line as another boot's. */
    char buf[4096];
    int fd = open(g_log, O_RDONLY);
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    ASSERT(n > 0);
    buf[n] = '\0';
    char *b = strstr(buf, "# boot: ");
    ASSERT(b != NULL && b[8] != '\n');
    b[8] = b[8] == '0' ? '1' : '0';
    fd = open(g_log, O_WRONLY | O_TRUNC);
    ASSERT(write(fd, buf, (size_t)n) == n);
    close(fd);

    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.other_boot, 1);
    ASSERT_INT_EQ(r.dirty, 2);
    ASSERT_INT_EQ(dirty_drive(&g_s, 9), 0);
    ASSERT_INT_EQ(dirty_drive(&g_s, 10), 0);
    ASSERT_INT_EQ(dirty_drive(&g_s, 20), (int)LR_ALL_DRIVES);
    state_done(&g_s);

    /* No boot line at all. */
    char *e = strchr(b, '\n');
    memmove(b, e + 1, strlen(e + 1) + 1);
    fd = open(g_log, O_WRONLY | O_TRUNC);
    ASSERT(write(fd, buf, strlen(buf)) == (ssize_t)strlen(buf));
    close(fd);
    state_init(&g_s, &g_cfg);
    ASSERT_INT_EQ(metadata_load(&g_s), 0);
    ASSERT_INT_EQ(intent_recover(&g_s, g_log, &r), 0);
    ASSERT_INT_EQ(r.other_boot, 1);
    ASSERT_INT_EQ(r.dirty, 2);
    state_done(&g_s);
    fixture_remove();
}

int main(void)
{
    printf("test_intent\n");
    RUN(test_no_log_is_clean);
    RUN(test_replay);
    RUN(test_replay_tree_rename);
    RUN(test_torn_tail);
    RUN(test_stale_log_not_replayed);
    RUN(test_sizes_reconciled);
    RUN(test_reset_and_close);
    RUN(test_replay_after_marker);
    RUN(test_replay_across_unwritten_marker);
    RUN(test_compact_keeps_later_records);
    RUN(test_replay_gone);
    RUN(test_other_boot);
    REPORT();
}
