#define _XOPEN_SOURCE 700
#include "test_harness.h"
#include "parity.h"
#include "journal.h"
#include "state.h"
#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <ftw.h>
#include <sys/stat.h>

#define BS 4096u

/* ------------------------------------------------------------------ */
/* Fixture: an array of real directories and files under a temp root.   */
/* ------------------------------------------------------------------ */

static char     g_root[64];
static lr_state g_s;            /* too large for the stack */
static lr_parity_handle g_ph;

static int rm_cb(const char *p, const struct stat *st, int flag, struct FTW *f)
{
    (void)st; (void)flag; (void)f;
    return remove(p);
}

static void fixture_root(void)
{
    snprintf(g_root, sizeof(g_root), "/tmp/lr_test_parity_XXXXXX");
    if (!mkdtemp(g_root)) { perror("mkdtemp"); exit(1); }
}

static void fixture_remove(void)
{
    nftw(g_root, rm_cb, 16, FTW_DEPTH | FTW_PHYS);
}

/* Bring up state + parity for nd drives and np levels over g_root.  The
 * parity files persist across calls, as they do across mounts. */
static void array_open(unsigned nd, unsigned np)
{
    static lr_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.block_size       = BS;
    cfg.placement_policy = LR_PLACE_ROUNDROBIN;
    cfg.parity_threads   = 1;
    for (unsigned d = 0; d < nd; d++) {
        snprintf(cfg.drives[d].name, 64, "d%u", d);
        snprintf(cfg.drives[d].dir, PATH_MAX, "%s/d%u/", g_root, d);
        mkdir(cfg.drives[d].dir, 0755);
    }
    cfg.drive_count = nd;
    for (unsigned p = 0; p < np; p++)
        snprintf(cfg.parity_path[p], PATH_MAX, "%s/parity%u", g_root, p);
    cfg.parity_levels = np;

    state_init(&g_s, &cfg);
    if (parity_open(&g_ph, &g_s.cfg) != 0) { fprintf(stderr, "parity_open\n"); exit(1); }
    g_s.parity = &g_ph;
}

static void array_close(void)
{
    parity_close(&g_ph);
    g_s.parity = NULL;
    state_done(&g_s);
}

static void real_path(char *out, size_t sz, unsigned d, const char *name)
{
    snprintf(out, sz, "%s/d%u/%s", g_root, d, name);
}

/* Register a file of `blocks` blocks on drive d at position pos.  With
 * fill != 0 its real file is (re)written with bytes derived from `seed`. */
static lr_file *add_file(unsigned d, const char *name, uint32_t pos,
                         uint32_t blocks, int fill, unsigned seed)
{
    lr_file *f = calloc(1, sizeof(lr_file));
    snprintf(f->vpath, sizeof(f->vpath), "/%s", name);
    real_path(f->real_path, sizeof(f->real_path), d, name);
    f->drive_idx        = d;
    f->parity_pos_start = pos;
    f->block_count      = blocks;
    f->size             = (int64_t)blocks * BS;
    f->mode             = S_IFREG | 0644;

    if (fill) {
        int fd = open(f->real_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        unsigned char buf[BS];
        for (uint32_t b = 0; b < blocks; b++) {
            for (unsigned i = 0; i < BS; i++)
                buf[i] = (unsigned char)((seed * 131u + b * 31u + i * 7u + (i >> 8)) & 0xff);
            if (write(fd, buf, BS) != (ssize_t)BS) { perror("write"); exit(1); }
        }
        close(fd);
    }

    state_insert_file(&g_s, f);
    state_rebuild_pos_index(&g_s, d);
    if (g_s.drives[d].pos_alloc.next_free < pos + blocks)
        g_s.drives[d].pos_alloc.next_free = pos + blocks;
    return f;
}

static int update_all(uint32_t npos)
{
    void *fp;
    void **v = lr_alloc_vector((int)(g_s.drive_count + g_ph.levels), BS, &fp);
    int rc = 0;
    for (uint32_t pos = 0; pos < npos; pos++)
        if (parity_update_position(&g_s, pos, v) != 0)
            rc = -1;
    free(fp);
    return rc;
}

static void read_real(const char *path, uint32_t blk, unsigned char *buf)
{
    int fd = open(path, O_RDONLY);
    memset(buf, 0, BS);
    if (fd >= 0) {
        if (pread(fd, buf, BS, (off_t)blk * BS) < 0) memset(buf, 0, BS);
        close(fd);
    }
}

/* ------------------------------------------------------------------ */
/* Encoding matrix                                                      */
/* ------------------------------------------------------------------ */

/* A drive's coefficient in a parity level is the same whatever the number
 * of drives and levels, so adding either leaves existing parity valid. */
static void test_matrix_independent_of_counts(void)
{
    static uint8_t big[(LR_DRIVE_MAX + LR_LEV_MAX) * LR_DRIVE_MAX];
    static uint8_t m[(LR_DRIVE_MAX + LR_LEV_MAX) * LR_DRIVE_MAX];
    parity_gen_matrix(big, LR_DRIVE_MAX, LR_LEV_MAX);

    for (unsigned j = 0; j < LR_DRIVE_MAX; j++)
        for (unsigned p = 0; p < LR_LEV_MAX; p++)
            ASSERT(big[(LR_DRIVE_MAX + p) * LR_DRIVE_MAX + j] != 0);

    unsigned nds[] = { 1, 2, 3, 7, 100, LR_DRIVE_MAX };
    for (unsigned a = 0; a < sizeof(nds) / sizeof(nds[0]); a++) {
        unsigned nd = nds[a];
        for (unsigned np = 1; np <= LR_LEV_MAX; np++) {
            parity_gen_matrix(m, nd, np);
            for (unsigned i = 0; i < nd; i++)
                for (unsigned j = 0; j < nd; j++)
                    ASSERT_INT_EQ(m[i * nd + j], i == j);
            for (unsigned p = 0; p < np; p++)
                for (unsigned j = 0; j < nd; j++)
                    ASSERT_INT_EQ(m[(nd + p) * nd + j],
                                  big[(LR_DRIVE_MAX + p) * LR_DRIVE_MAX + j]);
        }
    }
}

/* Any np lost drives can be solved for: every way of replacing up to np
 * data rows by parity rows leaves an invertible matrix. */
static void test_matrix_any_failures_decodable(void)
{
    for (unsigned nd = 1; nd <= 8; nd++) {
        for (unsigned np = 1; np <= 4; np++) {
            uint8_t m[(8 + 4) * 8], sub[8 * 8], inv[8 * 8];
            parity_gen_matrix(m, nd, np);
            /* lost = bitmask of failed data drives; parity rows are taken
             * lowest level first, as parity_recover_block does */
            for (unsigned lost = 1; lost < (1u << nd); lost++) {
                unsigned nlost = (unsigned)__builtin_popcount(lost);
                if (nlost > np)
                    continue;
                unsigned r = 0;
                for (unsigned d = 0; d < nd; d++)
                    if (!(lost & (1u << d)))
                        memcpy(sub + (r++) * nd, m + d * nd, nd);
                for (unsigned p = 0; p < nlost; p++)
                    memcpy(sub + (r++) * nd, m + (nd + p) * nd, nd);
                if (gf_invert_matrix(sub, inv, (int)nd) != 0) {
                    printf("    nd=%u np=%u lost=0x%x not invertible\n", nd, np, lost);
                    ASSERT(0);
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Update and recovery                                                  */
/* ------------------------------------------------------------------ */

/* Encode three drives with two parity levels; each block of each drive
 * comes back from parity alone, also with a second drive gone. */
static void test_update_then_recover(void)
{
    fixture_root();
    array_open(3, 2);
    lr_file *f0 = add_file(0, "a", 0, 4, 1, 1);
    lr_file *f1 = add_file(1, "b", 1, 4, 1, 2);
    lr_file *f2 = add_file(2, "c", 0, 3, 1, 3);
    ASSERT_INT_EQ(update_all(5), 0);

    unsigned char want[BS], got[BS];
    lr_file *fs[] = { f0, f1, f2 };
    for (unsigned d = 0; d < 3; d++) {
        for (uint32_t b = 0; b < fs[d]->block_count; b++) {
            read_real(fs[d]->real_path, b, want);
            ASSERT_INT_EQ(parity_recover_block(&g_s, d, fs[d]->parity_pos_start + b, got), 0);
            ASSERT(memcmp(want, got, BS) == 0);
        }
    }

    /* Two drives gone at once */
    read_real(f0->real_path, 2, want);
    char moved[PATH_MAX + 8];
    snprintf(moved, sizeof(moved), "%s.gone", f1->real_path);
    ASSERT_INT_EQ(rename(f1->real_path, moved), 0);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 2, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);

    array_close();
    fixture_remove();
}

/* A data block that should be there but cannot be read: parity is left as
 * it was (still good for recovering that block) instead of being rewritten
 * as if the block were zeros. */
static void test_unreadable_block_keeps_parity(void)
{
    fixture_root();
    array_open(2, 1);
    lr_file *f0 = add_file(0, "a", 0, 2, 1, 4);
    lr_file *f1 = add_file(1, "b", 0, 2, 1, 5);
    (void)f1;
    ASSERT_INT_EQ(update_all(2), 0);

    unsigned char want[BS], got[BS];
    read_real(f0->real_path, 1, want);

    char moved[PATH_MAX + 8];
    snprintf(moved, sizeof(moved), "%s.gone", f0->real_path);
    ASSERT_INT_EQ(rename(f0->real_path, moved), 0);     /* drive 0 "missing" */

    ASSERT(update_all(2) != 0);                         /* refused */
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);                 /* parity untouched */

    /* A real file shorter than its recorded size (being rebuilt, say) is
     * unreadable from the first block it lacks. */
    ASSERT_INT_EQ(rename(moved, f0->real_path), 0);
    ASSERT_INT_EQ(truncate(f0->real_path, BS + 10), 0);
    void *fp;
    void **v = lr_alloc_vector(3, BS, &fp);
    ASSERT_INT_EQ(parity_update_position(&g_s, 0, v), 0);   /* block 0 whole */
    ASSERT(parity_update_position(&g_s, 1, v) != 0);        /* block 1 short */
    free(fp);

    lr_scrub_result r;
    parity_scrub(&g_s, &r, 1);
    ASSERT_INT_EQ(r.read_errors, 1);
    ASSERT_INT_EQ(r.parity_mismatches, 0);

    array_close();
    fixture_remove();
}

/* The tail of a file: bytes past its recorded size count as zeros, and a
 * block wholly past it needs no real file at all. */
static void test_partial_last_block(void)
{
    fixture_root();
    array_open(2, 1);
    lr_file *f0 = add_file(0, "a", 0, 2, 1, 6);
    add_file(1, "b", 0, 2, 1, 7);
    f0->size = BS + 100;
    ASSERT_INT_EQ(truncate(f0->real_path, BS + 100), 0);
    ASSERT_INT_EQ(update_all(2), 0);

    unsigned char want[BS], got[BS];
    read_real(f0->real_path, 1, want);                  /* 100 bytes + zeros */
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);

    array_close();
    fixture_remove();
}

/* Parity written for two drives is still right after a third (empty) drive
 * and a second parity level are added. */
static void test_added_drive_keeps_parity(void)
{
    fixture_root();
    array_open(2, 1);
    add_file(0, "a", 0, 3, 1, 8);
    add_file(1, "b", 0, 3, 1, 9);
    ASSERT_INT_EQ(update_all(3), 0);
    array_close();

    array_open(3, 1);                                   /* one more drive */
    lr_file *f0 = add_file(0, "a", 0, 3, 0, 0);
    add_file(1, "b", 0, 3, 0, 0);
    lr_scrub_result r;
    parity_scrub(&g_s, &r, 0);
    ASSERT_INT_EQ(r.positions_checked, 3);
    ASSERT_INT_EQ(r.parity_mismatches, 0);
    ASSERT_INT_EQ(r.read_errors, 0);

    unsigned char want[BS], got[BS];
    read_real(f0->real_path, 2, want);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 2, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);
    array_close();

    array_open(3, 2);                                   /* one more level */
    add_file(0, "a", 0, 3, 0, 0);
    add_file(1, "b", 0, 3, 0, 0);
    parity_scrub(&g_s, &r, 1);                          /* fills level 2 */
    ASSERT_INT_EQ(r.parity_mismatches, 3);
    ASSERT_INT_EQ(r.parity_fixed, 3);
    parity_scrub(&g_s, &r, 0);
    ASSERT_INT_EQ(r.parity_mismatches, 0);
    array_close();

    fixture_remove();
}

/* Recovery refuses a position the journal says is not current. */
static void test_stale_position_refused(void)
{
    fixture_root();
    array_open(2, 1);
    add_file(0, "a", 0, 2, 1, 10);
    add_file(1, "b", 0, 2, 1, 11);
    ASSERT_INT_EQ(update_all(2), 0);

    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_s, 1000, 1), 0);  /* never started */
    g_s.journal = &j;
    journal_mark_dirty_range(&j, 1, 1);

    unsigned char got[BS];
    ASSERT_INT_EQ(journal_position_stale(&j, 0), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 1), 1);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 0, got), 0);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), LR_RECOVER_STALE);

    g_s.journal = NULL;
    journal_done(&j);
    array_close();
    fixture_remove();
}

int main(void)
{
    printf("test_parity\n");
    RUN(test_matrix_independent_of_counts);
    RUN(test_matrix_any_failures_decodable);
    RUN(test_update_then_recover);
    RUN(test_unreadable_block_keeps_parity);
    RUN(test_partial_last_block);
    RUN(test_added_drive_keeps_parity);
    RUN(test_stale_position_refused);
    REPORT();
}
