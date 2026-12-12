#define _XOPEN_SOURCE 700
#include "test_harness.h"
#include "parity.h"
#include "journal.h"
#include "state.h"
#include "config.h"
#include "sums.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <ftw.h>
#include <sys/stat.h>
#include <time.h>

#include <pthread.h>
#include <errno.h>
#include <time.h>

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

#define TEST_ARRAY "0123456789abcdef0123456789abcdef"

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
    if (parity_open(&g_ph, &g_s.cfg, TEST_ARRAY, 0) != 0) { fprintf(stderr, "parity_open\n"); exit(1); }
    g_s.parity = &g_ph;
    g_s.parity_valid = (1u << np) - 1;                  /* all levels in use */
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
    char vpath[PATH_MAX + 2], real[PATH_MAX + 64];
    snprintf(vpath, sizeof(vpath), "/%s", name);
    real_path(real, sizeof(real), d, name);
    f->vpath     = strdup(vpath);
    f->real_path = strdup(real);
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
        if (parity_update_position(&g_s, pos, v, NULL) != 0)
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
        for (unsigned np = 1; np <= LR_LEV_MAX; np++) {
            uint8_t m[(8 + LR_LEV_MAX) * 8], sub[8 * 8], inv[8 * 8];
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

/* For 250 drives (the most there can be) checking every loss set is out of
 * reach, but the surviving drives contribute identity rows, so the matrix
 * is invertible exactly when the k x k block of the first k parity rows
 * over the k lost drives is.  Sampled loss sets of every size up to 6. */
static void test_matrix_full_array_decodable(void)
{
    static uint8_t m[(LR_DRIVE_MAX + LR_LEV_MAX) * LR_DRIVE_MAX];
    const unsigned nd = LR_DRIVE_MAX, np = LR_LEV_MAX;
    parity_gen_matrix(m, nd, np);
    uint32_t seed = 12345;
    for (unsigned trial = 0; trial < 20000; trial++) {
        unsigned k = 1 + trial % np, lost[LR_LEV_MAX];
        for (unsigned i = 0; i < k; i++) {
            unsigned d;
            int again;
            do {                                    /* distinct drives */
                seed = seed * 1103515245u + 12345u;
                d = (seed >> 8) % nd;
                again = 0;
                for (unsigned j = 0; j < i; j++)
                    again |= lost[j] == d;
            } while (again);
            lost[i] = d;
        }
        uint8_t sub[LR_LEV_MAX * LR_LEV_MAX], inv[LR_LEV_MAX * LR_LEV_MAX];
        for (unsigned p = 0; p < k; p++)
            for (unsigned j = 0; j < k; j++)
                sub[p * k + j] = m[(nd + p) * nd + lost[j]];
        if (gf_invert_matrix(sub, inv, (int)k) != 0) {
            printf("    k=%u not invertible (trial %u)\n", k, trial);
            ASSERT(0);
            return;
        }
    }
}

/* GF(2^8) multiply with ISA-L's polynomial x^8+x^4+x^3+x^2+1, written out
 * here so the known answers below do not rest on the library alone. */
static uint8_t gf_mul_ref(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    while (b) {
        if (b & 1)
            r ^= a;
        a = (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1d : 0));
        b >>= 1;
    }
    return r;
}

/* Parity on disk depends on the exact coefficients: pin them, and one
 * encoded block, so a change that would make existing parity wrong cannot
 * pass unnoticed. */
static void test_coefficients_known_answer(void)
{
    static const uint8_t want[LR_LEV_MAX][3] = {
        { 0xe8, 0x75, 0x42 }, { 0x75, 0xe8, 0xd4 }, { 0x7f, 0xff, 0x7e },
        { 0xff, 0x7f, 0xfd }, { 0x7e, 0xfd, 0x7f }, { 0xfd, 0x7e, 0xff },
    };
    uint8_t m[(3 + LR_LEV_MAX) * 3];
    parity_gen_matrix(m, 3, LR_LEV_MAX);
    for (unsigned p = 0; p < LR_LEV_MAX; p++)
        for (unsigned j = 0; j < 3; j++) {
            ASSERT_INT_EQ(m[(3 + p) * 3 + j], want[p][j]);
            /* The inverse of element (250 + level) ^ drive. */
            ASSERT_INT_EQ(gf_mul_ref(m[(3 + p) * 3 + j],
                                     (uint8_t)((LR_DRIVE_MAX + p) ^ j)), 1);
        }
    static uint8_t big[(LR_DRIVE_MAX + LR_LEV_MAX) * LR_DRIVE_MAX];
    parity_gen_matrix(big, LR_DRIVE_MAX, LR_LEV_MAX);
    ASSERT_INT_EQ(big[(LR_DRIVE_MAX + 5) * LR_DRIVE_MAX + 249], 0x7a);
    ASSERT_INT_EQ(big[(LR_DRIVE_MAX + 2) * LR_DRIVE_MAX + 100], 0x0b);

    /* Three drives of 16 bytes, two levels. */
    static const uint8_t want_par[2][16] = {
        { 0xeb, 0x9f, 0x2b, 0xd9, 0xec, 0x39, 0x9e, 0x6c,
          0x73, 0x44, 0xde, 0x5d, 0x19, 0x53, 0x73, 0xf0 },
        { 0x9f, 0x80, 0xa2, 0xb0, 0xa3, 0x7b, 0xd6, 0xc4,
          0x39, 0x52, 0x21, 0xd7, 0x20, 0x51, 0x78, 0x8e },
    };
    uint8_t mat[(3 + 2) * 3], tbl[32 * 3 * 2];
    parity_gen_matrix(mat, 3, 2);
    ec_init_tables(3, 2, mat + 9, tbl);
    uint8_t d[3][16], par[2][16];
    uint8_t *src[3] = { d[0], d[1], d[2] }, *dst[2] = { par[0], par[1] };
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 16; i++)
            d[k][i] = (uint8_t)(k * 31 + i * 7 + 1);
    ec_encode_data(16, 3, 2, tbl, src, dst);
    for (int l = 0; l < 2; l++)
        for (int i = 0; i < 16; i++) {
            ASSERT_INT_EQ(par[l][i], want_par[l][i]);
            uint8_t ref = 0;
            for (int k = 0; k < 3; k++)
                ref ^= gf_mul_ref(mat[(3 + l) * 3 + k], d[k][i]);
            ASSERT_INT_EQ(par[l][i], ref);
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

/* With np levels, every drive's block comes back with np drives gone (the
 * one asked for among them); with np + 1 gone recovery is refused rather
 * than answered wrongly.  np 3 to 6 on np + 2 drives. */
static void test_recover_up_to_np_lost(void)
{
    for (unsigned np = 3; np <= LR_LEV_MAX; np++) {
        unsigned nd = np + 2;
        fixture_root();
        array_open(nd, np);
        lr_file *fs[LR_LEV_MAX + 2];
        for (unsigned d = 0; d < nd; d++) {
            char name[8];
            snprintf(name, sizeof(name), "f%u", d);
            fs[d] = add_file(d, name, 0, 2, 1, 40 + d);
        }
        ASSERT_INT_EQ(update_all(2), 0);

        unsigned char want[LR_LEV_MAX + 2][BS], got[BS];
        for (unsigned d = 0; d < nd; d++)
            read_real(fs[d]->real_path, 1, want[d]);

        /* Drives 0 .. np-1 gone: each of them comes back. */
        char moved[LR_LEV_MAX + 2][PATH_MAX + 8];
        for (unsigned d = 0; d < np; d++) {
            snprintf(moved[d], sizeof(moved[d]), "%s.gone", fs[d]->real_path);
            ASSERT_INT_EQ(rename(fs[d]->real_path, moved[d]), 0);
        }
        for (unsigned d = 0; d < np; d++) {
            memset(got, 0, BS);
            ASSERT_INT_EQ(parity_recover_block(&g_s, d, 1, got), 0);
            ASSERT(memcmp(want[d], got, BS) == 0);
        }

        /* One more gone: too many. */
        snprintf(moved[np], sizeof(moved[np]), "%s.gone", fs[np]->real_path);
        ASSERT_INT_EQ(rename(fs[np]->real_path, moved[np]), 0);
        ASSERT(parity_recover_block(&g_s, 0, 1, got) != 0);

        array_close();
        fixture_remove();
    }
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
    ASSERT_INT_EQ(parity_update_position(&g_s, 0, v, NULL), 0);   /* block 0 whole */
    ASSERT(parity_update_position(&g_s, 1, v, NULL) != 0);        /* block 1 short */
    free(fp);

    lr_scrub_result r;
    parity_scrub(&g_s, &r, 1, NULL);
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

/* A real file longer than its record: parity covers only the bytes the
 * record says the file has (what a rebuild writes back). */
static void test_parity_follows_recorded_size(void)
{
    fixture_root();
    array_open(2, 1);
    lr_file *f0 = add_file(0, "a", 0, 2, 1, 6);          /* 2 full blocks */
    add_file(1, "b", 0, 2, 1, 7);
    f0->size = BS + 100;                                 /* record: less */
    ASSERT_INT_EQ(update_all(2), 0);

    unsigned char want[BS], got[BS];
    read_real(f0->real_path, 1, want);
    memset(want + 100, 0, BS - 100);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);

    array_close();
    fixture_remove();
}

/* Positions that hold only zeros (holes) get zero parity, kept inside the
 * file: it reads back, recovers and scrubs as written. */
static void test_zero_parity_block(void)
{
    fixture_root();
    array_open(2, 1);
    lr_file *f0 = add_file(0, "z0", 0, 2, 0, 0);
    lr_file *f1 = add_file(1, "z1", 0, 2, 0, 0);
    for (int k = 0; k < 2; k++) {                        /* all holes */
        const char *rp = k ? f1->real_path : f0->real_path;
        close(open(rp, O_CREAT | O_WRONLY, 0644));
        ASSERT_INT_EQ(truncate(rp, 2 * BS), 0);
    }
    ASSERT_INT_EQ(update_all(2), 0);

    struct stat st;
    ASSERT_INT_EQ(stat(g_s.cfg.parity_path[0], &st), 0);
    ASSERT_INT_EQ(st.st_size, LR_PARITY_HDR + 2 * BS);
    unsigned char got[BS], zero[BS];
    memset(zero, 0, BS);
    ASSERT_INT_EQ(parity_read_block(&g_ph, 0, 1, got), 0);   /* inside */
    ASSERT(memcmp(got, zero, BS) == 0);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 1, 0, got), 0);
    ASSERT(memcmp(got, zero, BS) == 0);
    lr_scrub_result r;
    parity_scrub(&g_s, &r, 0, NULL);
    ASSERT_INT_EQ(r.parity_mismatches, 0);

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
    parity_scrub(&g_s, &r, 0, NULL);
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
    parity_scrub(&g_s, &r, 1, NULL);                          /* fills level 2 */
    ASSERT_INT_EQ(r.parity_mismatches, 3);
    ASSERT_INT_EQ(r.parity_fixed, 3);
    parity_scrub(&g_s, &r, 0, NULL);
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
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, 1, 1);

    unsigned char got[BS];
    ASSERT_INT_EQ(journal_position_stale(&j, 0), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 1), 1);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 0, got), 0);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), LR_RECOVER_STALE);

    journal_done(&j);                   /* worker stopped before the pointer goes */
    g_s.journal = NULL;
    array_close();
    fixture_remove();
}

/* Recovery takes whichever levels can be used: one that is out of use, or
 * whose file does not hold the block, is passed over for the next. */
static void test_recover_uses_any_usable_level(void)
{
    fixture_root();
    array_open(2, 2);
    lr_file *f0 = add_file(0, "a", 0, 2, 1, 12);
    add_file(1, "b", 0, 2, 1, 13);
    ASSERT_INT_EQ(update_all(2), 0);

    unsigned char want[BS], got[BS];
    read_real(f0->real_path, 1, want);
    char moved[PATH_MAX + 8];
    snprintf(moved, sizeof(moved), "%s.gone", f0->real_path);
    ASSERT_INT_EQ(rename(f0->real_path, moved), 0);     /* drive 0 "missing" */

    /* Level 1 out of use: level 2 alone decodes. */
    g_s.parity_valid = 0x2;
    memset(got, 0, BS);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);

    /* No level in use: nothing to decode with. */
    g_s.parity_valid = 0;
    ASSERT(parity_recover_block(&g_s, 0, 1, got) != 0);

    /* Level 1 in use, but its file has lost the block: not read as zeros,
     * and level 2 takes over. */
    g_s.parity_valid = 0x3;
    ASSERT_INT_EQ(truncate(g_s.cfg.parity_path[0], LR_PARITY_HDR + BS), 0);
    memset(got, 0, BS);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);

    /* Both files short: refused rather than decoded from zeros. */
    ASSERT_INT_EQ(truncate(g_s.cfg.parity_path[1], LR_PARITY_HDR + BS + 17), 0);
    ASSERT(parity_recover_block(&g_s, 0, 1, got) != 0);

    /* A scrub sees the missing blocks as mismatches, and repair puts them
     * back. */
    ASSERT_INT_EQ(rename(moved, f0->real_path), 0);
    lr_scrub_result r;
    parity_scrub(&g_s, &r, 1, NULL);
    ASSERT_INT_EQ(r.parity_mismatches, 1);
    ASSERT_INT_EQ(r.parity_fixed, 1);
    ASSERT_INT_EQ(rename(f0->real_path, moved), 0);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);

    array_close();
    fixture_remove();
}

/* A scrub publishes how far it has got, and stops when asked (scrub-stop on
 * the socket sets scrub_cancel), whoever started it.  Holding parity_lock
 * keeps the scrub at its first position until the request is in. */
struct scrub_arg { lr_scrub_result r; int rc; };

static void *scrub_thread(void *p)
{
    struct scrub_arg *a = p;
    a->rc = parity_scrub(&g_s, &a->r, 0, NULL);
    return NULL;
}

static void test_scrub_progress_and_stop(void)
{
    fixture_root();
    array_open(2, 1);
    add_file(0, "a", 0, 50, 1, 31);
    add_file(1, "b", 0, 50, 1, 32);
    ASSERT_INT_EQ(update_all(50), 0);

    struct scrub_arg a;
    memset(&a, 0, sizeof(a));
    pthread_rwlock_wrlock(&g_s.parity_lock);
    pthread_t t;
    ASSERT_INT_EQ(pthread_create(&t, NULL, scrub_thread, &a), 0);
    struct timespec ms = { 0, 1000000 };
    for (int i = 0; i < 5000 && __atomic_load_n(&g_s.scrub_end, __ATOMIC_RELAXED) == 0; i++)
        nanosleep(&ms, NULL);
    ASSERT_INT_EQ(__atomic_load_n(&g_s.scrub_end, __ATOMIC_RELAXED), 50);
    ASSERT(__atomic_load_n(&g_s.scrub_pos, __ATOMIC_RELAXED) <= 1);
    __atomic_store_n(&g_s.scrub_cancel, 1, __ATOMIC_RELEASE);
    pthread_rwlock_unlock(&g_s.parity_lock);
    pthread_join(t, NULL);

    ASSERT_INT_EQ(a.rc, 1);                             /* stopped early */
    ASSERT(a.r.positions_checked <= 1);
    ASSERT_INT_EQ(__atomic_load_n(&g_s.scrub_end, __ATOMIC_RELAXED), 0);

    /* The next scrub starts afresh and runs to the end. */
    lr_scrub_result r;
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.positions_checked, 50);

    array_close();
    fixture_remove();
}

/* A parity block that cannot be read is a read error to a scrub; a repair
 * writes the parity it computed over it (a bad sector is made good by
 * writing it), and counts the position as fixed. */
static void test_repair_rewrites_unreadable_parity(void)
{
    fixture_root();
    array_open(2, 1);
    add_file(0, "a", 0, 1, 1, 21);
    add_file(1, "b", 0, 1, 1, 22);
    ASSERT_INT_EQ(update_all(1), 0);

    /* Wrong bytes in the stored block, and the block unreadable (the
     * descriptor is write-only, so pread fails and pwrite works). */
    int fd = open(g_s.cfg.parity_path[0], O_WRONLY);
    ASSERT(fd >= 0);
    unsigned char junk[BS];
    memset(junk, 0xa5, BS);
    ASSERT_INT_EQ(pwrite(fd, junk, BS, LR_PARITY_HDR), BS);
    close(g_ph.fds[0]);
    g_ph.fds[0] = fd;

    lr_scrub_result r;
    parity_scrub(&g_s, &r, 0, NULL);
    ASSERT_INT_EQ(r.read_errors, 1);
    ASSERT_INT_EQ(r.parity_fixed, 0);
    parity_scrub(&g_s, &r, 1, NULL);
    ASSERT_INT_EQ(r.read_errors, 0);
    ASSERT_INT_EQ(r.parity_fixed, 1);

    /* Readable again: the block holds the right parity. */
    close(g_ph.fds[0]);
    g_ph.fds[0] = open(g_s.cfg.parity_path[0], O_RDWR);
    ASSERT(g_ph.fds[0] >= 0);
    parity_scrub(&g_s, &r, 0, NULL);
    ASSERT_INT_EQ(r.parity_mismatches, 0);
    ASSERT_INT_EQ(r.read_errors, 0);

    array_close();
    fixture_remove();
}

/* A repair that cannot write the parity it computed fixes nothing: the
 * position counts as an error, and the bad block is still there. */
static void test_repair_cannot_write(void)
{
    fixture_root();
    array_open(2, 1);
    add_file(0, "a", 0, 1, 1, 23);
    add_file(1, "b", 0, 1, 1, 24);
    ASSERT_INT_EQ(update_all(1), 0);

    int wfd = open(g_s.cfg.parity_path[0], O_WRONLY);
    ASSERT(wfd >= 0);
    unsigned char junk[BS];
    memset(junk, 0x5a, BS);
    ASSERT_INT_EQ(pwrite(wfd, junk, BS, LR_PARITY_HDR), BS);
    close(wfd);

    /* Read-only descriptor: the scrub reads, the repair cannot write. */
    close(g_ph.fds[0]);
    g_ph.fds[0] = open(g_s.cfg.parity_path[0], O_RDONLY);
    ASSERT(g_ph.fds[0] >= 0);
    lr_scrub_result r;
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 1, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 1);
    ASSERT_INT_EQ(r.parity_fixed, 0);
    ASSERT_INT_EQ(r.read_errors, 1);

    close(g_ph.fds[0]);
    g_ph.fds[0] = open(g_s.cfg.parity_path[0], O_RDWR);
    ASSERT(g_ph.fds[0] >= 0);
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 1);              /* still bad */

    array_close();
    fixture_remove();
}

/* A parity write that fails is reported per level and does not stop the
 * other levels from being written. */
static void test_update_reports_failed_levels(void)
{
    fixture_root();
    array_open(2, 2);
    lr_file *f0 = add_file(0, "a", 0, 1, 1, 14);
    add_file(1, "b", 0, 1, 1, 15);

    /* Level 1 cannot be written (read-only descriptor). */
    close(g_ph.fds[0]);
    g_ph.fds[0] = open(g_s.cfg.parity_path[0], O_RDONLY);
    ASSERT(g_ph.fds[0] >= 0);

    void *fp;
    void **v = lr_alloc_vector(4, BS, &fp);
    uint32_t failed = 0xffff;
    ASSERT_INT_EQ(parity_update_position(&g_s, 0, v, &failed), 0);
    ASSERT_INT_EQ((int)failed, 0x1);
    free(fp);

    /* Level 2 got its block: with level 1 out of use, recovery works. */
    unsigned char want[BS], got[BS];
    read_real(f0->real_path, 0, want);
    char moved[PATH_MAX + 8];
    snprintf(moved, sizeof(moved), "%s.gone", f0->real_path);
    ASSERT_INT_EQ(rename(f0->real_path, moved), 0);
    g_s.parity_valid = 0x2;
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 0, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);
    ASSERT_INT_EQ(rename(moved, f0->real_path), 0);

    /* Neither level can be written: both are reported. */
    close(g_ph.fds[1]);
    g_ph.fds[1] = open(g_s.cfg.parity_path[1], O_RDONLY);
    ASSERT(g_ph.fds[1] >= 0);
    v = lr_alloc_vector(4, BS, &fp);
    failed = 0;
    ASSERT_INT_EQ(parity_update_position(&g_s, 0, v, &failed), 0);
    ASSERT_INT_EQ((int)failed, 0x3);
    free(fp);

    array_close();
    fixture_remove();
}

/* Which levels a mount may trust. */
static void test_check_levels(void)
{
    fixture_root();
    array_open(2, 3);
    add_file(0, "a", 0, 2, 1, 16);
    add_file(1, "b", 0, 2, 1, 17);
    ASSERT_INT_EQ(update_all(2), 0);

    /* A new array: every open level. */
    g_s.content_loaded = 0;
    g_s.parity_valid   = 0;
    ASSERT_INT_EQ((int)parity_check_levels(&g_s, 1), 0x7);

    /* An existing one: what the content file says ... */
    g_s.content_loaded = 1;
    g_s.parity_valid   = 0x7;
    ASSERT_INT_EQ((int)parity_check_levels(&g_s, 1), 0x7);
    g_s.parity_valid   = 0x5;
    ASSERT_INT_EQ((int)parity_check_levels(&g_s, 1), 0x5);

    /* ... less a level whose file is empty (a replaced parity disk) ... */
    g_s.parity_valid   = 0x7;
    ASSERT_INT_EQ(truncate(g_s.cfg.parity_path[1], 0), 0);
    ASSERT_INT_EQ((int)parity_check_levels(&g_s, 1), 0x5);

    /* ... less one that is not open ... */
    close(g_ph.fds[2]);
    g_ph.fds[2] = -1;
    ASSERT_INT_EQ((int)parity_check_levels(&g_s, 1), 0x1);

    /* ... and none at all once the drive order has changed. */
    g_s.drive_order_changed = 1;
    ASSERT_INT_EQ((int)parity_check_levels(&g_s, 1), 0);

    array_close();
    fixture_remove();
}

/* A level the array already has is not created when its file is missing. */
static void test_open_does_not_recreate(void)
{
    fixture_root();
    array_open(2, 2);
    static lr_config cfg;
    cfg = g_s.cfg;
    array_close();
    ASSERT_INT_EQ(unlink(cfg.parity_path[0]), 0);
    lr_parity_handle ph;
    ASSERT_INT_EQ(parity_open(&ph, &cfg, TEST_ARRAY, 2), 0); /* both must exist */
    ASSERT(ph.fds[0] < 0);
    ASSERT(ph.fds[1] >= 0);
    ASSERT_INT_EQ((int)parity_open_mask(&ph), 0x2);
    ASSERT(access(cfg.parity_path[0], F_OK) != 0);      /* still missing */
    parity_close(&ph);

    ASSERT_INT_EQ(parity_open(&ph, &cfg, TEST_ARRAY, 0), 0); /* a new array */
    ASSERT(ph.fds[0] >= 0);
    ASSERT_INT_EQ(access(cfg.parity_path[0], F_OK), 0);
    parity_close(&ph);

    fixture_remove();
}

/* Every parity file names its array, level and block size; one that names
 * something else, is not a parity file, or is in use, is refused, and left
 * as it is. */
static void test_open_checks_header(void)
{
    fixture_root();
    array_open(2, 2);
    static lr_config cfg;
    cfg = g_s.cfg;
    array_close();

    lr_parity_handle ph;
    struct stat st;
    ASSERT_INT_EQ(stat(cfg.parity_path[0], &st), 0);
    ASSERT_INT_EQ((int)st.st_size, LR_PARITY_HDR);
    ASSERT_INT_EQ((int)(st.st_mode & 0777), 0600);

    /* A header and nothing else holds nothing to lose: it is rewritten for
     * whichever array opens it. */
    ASSERT_INT_EQ(parity_open(&ph, &cfg, "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee", 2), 0);
    parity_close(&ph);
    ASSERT_INT_EQ(parity_open(&ph, &cfg, TEST_ARRAY, 2), 0);
    parity_close(&ph);

    /* With data after the header, it is checked. */
    ASSERT_INT_EQ(truncate(cfg.parity_path[0], LR_PARITY_HDR + BS), 0);
    ASSERT_INT_EQ(truncate(cfg.parity_path[1], LR_PARITY_HDR + BS), 0);

    /* Another array's. */
    ASSERT_INT_EQ(parity_open(&ph, &cfg, "ffffffffffffffffffffffffffffffff", 2),
                  LR_PARITY_REFUSE);
    ASSERT(ph.fds[0] < 0 && ph.fds[1] < 0);

    /* The two files exchanged. */
    static lr_config sw;
    sw = cfg;
    snprintf(sw.parity_path[0], PATH_MAX, "%s", cfg.parity_path[1]);
    snprintf(sw.parity_path[1], PATH_MAX, "%s", cfg.parity_path[0]);
    ASSERT_INT_EQ(parity_open(&ph, &sw, TEST_ARRAY, 2), LR_PARITY_REFUSE);

    /* Another block size. */
    sw = cfg;
    sw.block_size = cfg.block_size * 2;
    ASSERT_INT_EQ(parity_open(&ph, &sw, TEST_ARRAY, 2), LR_PARITY_REFUSE);

    /* In use by another handle (another process, in real life: flock locks
     * belong to the open file, so a second open conflicts too). */
    lr_parity_handle ph2;
    ASSERT_INT_EQ(parity_open(&ph, &cfg, TEST_ARRAY, 2), 0);
    ASSERT_INT_EQ(parity_open(&ph2, &cfg, TEST_ARRAY, 2), LR_PARITY_REFUSE);
    parity_close(&ph);

    /* Not a parity file at all: refused and not touched. */
    FILE *f = fopen(cfg.parity_path[1], "w");
    fputs("precious\n", f);
    fclose(f);
    ASSERT_INT_EQ(parity_open(&ph, &cfg, TEST_ARRAY, 2), LR_PARITY_REFUSE);
    ASSERT_INT_EQ(stat(cfg.parity_path[1], &st), 0);
    ASSERT_INT_EQ((int)st.st_size, 9);

    /* Empty (a new disk): given a header; group/other access removed. */
    ASSERT_INT_EQ(truncate(cfg.parity_path[1], 0), 0);
    ASSERT_INT_EQ(chmod(cfg.parity_path[1], 0644), 0);
    ASSERT_INT_EQ(parity_open(&ph, &cfg, TEST_ARRAY, 2), 0);
    ASSERT(ph.fds[0] >= 0 && ph.fds[1] >= 0);
    ASSERT_INT_EQ((int)parity_level_size(&ph, 1), 0);
    parity_close(&ph);
    ASSERT_INT_EQ(stat(cfg.parity_path[1], &st), 0);
    ASSERT_INT_EQ((int)st.st_size, LR_PARITY_HDR);
    ASSERT_INT_EQ((int)(st.st_mode & 0777), 0600);

    fixture_remove();
}

/* A scrub leaves levels that are out of use alone, skips positions the
 * journal still has to write, and stops when told to. */
static void test_scrub_scope(void)
{
    fixture_root();
    array_open(2, 2);
    add_file(0, "a", 0, 3, 1, 18);
    add_file(1, "b", 0, 3, 1, 19);
    ASSERT_INT_EQ(update_all(3), 0);

    /* Damage level 2 at position 1. */
    unsigned char junk[BS];
    memset(junk, 0xA5, BS);
    ASSERT_INT_EQ(parity_write_block(&g_ph, 1, 1, junk), 0);

    lr_scrub_result r;
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 1);

    g_s.parity_valid = 0x1;                             /* level 2 out of use */
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 1, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 0);
    ASSERT_INT_EQ(r.parity_fixed, 0);
    g_s.parity_valid = 0x3;

    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_s, 1000, 1), 0);  /* never started */
    g_s.journal = &j;
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, 1, 1);
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 1, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 0);              /* the journal's to write */
    ASSERT_INT_EQ(r.parity_fixed, 0);
    ASSERT_INT_EQ(r.positions_pending, 1);
    journal_done(&j);                   /* worker stopped before the pointer goes */
    g_s.journal = NULL;

    volatile int stop = 1;
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 1, &stop), 1);
    ASSERT_INT_EQ(r.positions_checked, 0);

    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 1, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 1);
    ASSERT_INT_EQ(r.parity_fixed, 1);

    array_close();
    fixture_remove();
}

/* Rewrite a registered file's contents with a new pattern. */
static void refill(lr_file *f, unsigned seed)
{
    int fd = open(f->real_path, O_WRONLY | O_TRUNC | O_CREAT, 0644);
    unsigned char buf[BS];
    for (uint32_t b = 0; b < f->block_count; b++) {
        for (unsigned i = 0; i < BS; i++)
            buf[i] = (unsigned char)((seed * 131u + b * 31u + i * 7u + (i >> 8)) & 0xff);
        if (write(fd, buf, BS) != (ssize_t)BS) { perror("write"); exit(1); }
    }
    close(fd);
}

static void nap_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* The drain: a parity level whose writes fail leaves its positions stale on
 * that level only, and the other levels go on being usable. */
static void test_drain_failure_is_per_level(void)
{
    fixture_root();
    array_open(2, 2);
    lr_file *f0 = add_file(0, "a", 0, 2, 1, 20);
    add_file(1, "b", 0, 2, 1, 21);
    ASSERT_INT_EQ(update_all(2), 0);

    /* Level 1 stops taking writes; the data then changes. */
    close(g_ph.fds[0]);
    g_ph.fds[0] = open(g_s.cfg.parity_path[0], O_RDONLY);
    ASSERT(g_ph.fds[0] >= 0);
    refill(f0, 22);

    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_s, 50, 1), 0);
    g_s.journal = &j;
    ASSERT_INT_EQ(journal_start(&j), 0);
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, 0, 2);
    journal_flush(&j);

    ASSERT_INT_EQ((int)journal_stale_levels(&j, 0), 0x1);
    ASSERT_INT_EQ((int)journal_stale_levels(&j, 1), 0x1);
    ASSERT_INT_EQ((int)__atomic_load_n(&g_s.parity_valid, __ATOMIC_ACQUIRE), 0x3);          /* a few failures: still in use */

    /* Drive 0 goes missing: level 2 recovers the new contents. */
    unsigned char want[BS], got[BS];
    read_real(f0->real_path, 1, want);
    char moved[PATH_MAX + 8];
    snprintf(moved, sizeof(moved), "%s.gone", f0->real_path);
    ASSERT_INT_EQ(rename(f0->real_path, moved), 0);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);

    /* With level 2 out of use as well there is nothing current left. */
    g_s.parity_valid = 0x1;
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), LR_RECOVER_STALE);
    g_s.parity_valid = 0x3;

    journal_done(&j);                   /* worker stopped before the pointer goes */
    g_s.journal = NULL;
    array_close();
    fixture_remove();
}

/* Marks the positions of the test array over and over until told to stop
 * (or for 4 s at most). */
static int g_writer_stop;                   /* atomic */
static void *steady_writer(void *arg)
{
    lr_journal *j = arg;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (uint32_t pos = 0; !__atomic_load_n(&g_writer_stop, __ATOMIC_ACQUIRE);
         pos = (pos + 1) % 256) {
        journal_mark_dirty_range(j, LR_ALL_DRIVES, pos, 1);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (t.tv_sec - t0.tv_sec >= 4)
            break;
    }
    return NULL;
}

/* An fsync waits for the positions dirty when it was called, not for a
 * moment when nothing at all is dirty: a writer that never stops elsewhere
 * does not hold it up. */
static void test_flush_not_held_up_by_other_writers(void)
{
    fixture_root();
    array_open(2, 1);
    add_file(0, "a", 0, 256, 1, 30);
    add_file(1, "b", 0, 256, 1, 31);
    add_file(1, "c", 300, 1, 1, 32);

    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_s, 50, 1), 0);
    g_s.journal = &j;
    ASSERT_INT_EQ(journal_start(&j), 0);

    __atomic_store_n(&g_writer_stop, 0, __ATOMIC_RELEASE);
    pthread_t t;
    ASSERT_INT_EQ(pthread_create(&t, NULL, steady_writer, &j), 0);
    nap_ms(100);

    struct timespec a, b;
    double worst = 0;
    for (int i = 0; i < 3; i++) {
        journal_mark_dirty_range(&j, LR_ALL_DRIVES, 300, 1);
        clock_gettime(CLOCK_MONOTONIC, &a);
        journal_flush(&j);
        clock_gettime(CLOCK_MONOTONIC, &b);
        double dt = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
        if (dt > worst)
            worst = dt;
        ASSERT_INT_EQ(journal_position_stale(&j, 300), 0);
    }
    __atomic_store_n(&g_writer_stop, 1, __ATOMIC_RELEASE);
    pthread_join(t, NULL);
    ASSERT(worst < 1.5);

    journal_done(&j);                   /* worker stopped before the pointer goes */
    g_s.journal = NULL;
    array_close();
    fixture_remove();
}

/* A parity write that finds no space says so: files are then not given
 * more positions until there is room again. */
static void test_full_parity_volume_noticed(void)
{
    fixture_root();
    array_open(1, 1);
    unsigned char buf[BS];
    memset(buf, 0x5a, sizeof(buf));
    ASSERT_INT_EQ(parity_write_block(&g_ph, 0, 0, buf), 0);
    ASSERT_INT_EQ(g_ph.nospace, 0);

    close(g_ph.fds[0]);
    g_ph.fds[0] = open("/dev/full", O_WRONLY);
    ASSERT(g_ph.fds[0] >= 0);
    ASSERT_INT_EQ(parity_write_block(&g_ph, 0, 1, buf), -1);
    ASSERT_INT_EQ(errno, ENOSPC);
    ASSERT_INT_EQ(g_ph.nospace, 1);

    array_close();
    fixture_remove();
}

/* A level that keeps failing is taken out of use as a whole. */
static void test_failing_level_is_parked(void)
{
    fixture_root();
    array_open(2, 2);
    enum { N = 1100 };                                  /* > LR_LEVEL_FAIL_MAX */
    add_file(0, "a", 0, N, 1, 23);
    add_file(1, "b", 0, N, 1, 24);

    close(g_ph.fds[0]);
    g_ph.fds[0] = open(g_s.cfg.parity_path[0], O_RDONLY);
    ASSERT(g_ph.fds[0] >= 0);

    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_s, 50, 2), 0);
    g_s.journal = &j;
    ASSERT_INT_EQ(journal_start(&j), 0);
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, 0, N);
    journal_flush(&j);

    ASSERT_INT_EQ((int)g_s.parity_valid, 0x2);
    ASSERT_INT_EQ((int)journal_stale_levels(&j, 5), 0); /* current on what is in use */

    lr_scrub_result r;
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.positions_checked, N);
    ASSERT_INT_EQ(r.parity_mismatches, 0);

    journal_done(&j);                   /* worker stopped before the pointer goes */
    g_s.journal = NULL;
    array_close();
    fixture_remove();
}

/* A level that is open but not in use (new, or back after being away) is
 * written in full by the worker and then put into use. */
static void test_resync_writes_new_level(void)
{
    fixture_root();
    array_open(2, 2);
    enum { N = 200 };                                   /* several worker cycles */
    lr_file *f0 = add_file(0, "a", 0, N, 1, 25);
    add_file(1, "b", 0, N, 1, 26);
    ASSERT_INT_EQ(update_all(N), 0);

    ASSERT_INT_EQ(truncate(g_s.cfg.parity_path[1], 0), 0);
    g_s.parity_valid = 0x1;

    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_s, 50, 1), 0);
    g_s.journal = &j;
    ASSERT_INT_EQ(journal_start(&j), 0);
    for (int i = 0; i < 400 && __atomic_load_n(&g_s.parity_valid, __ATOMIC_ACQUIRE) != 0x3; i++)
        nap_ms(10);
    ASSERT_INT_EQ((int)__atomic_load_n(&g_s.parity_valid, __ATOMIC_ACQUIRE), 0x3);

    lr_scrub_result r;
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.positions_checked, N);
    ASSERT_INT_EQ(r.parity_mismatches, 0);

    /* And it decodes on its own. */
    unsigned char want[BS], got[BS];
    read_real(f0->real_path, N - 1, want);
    char moved[PATH_MAX + 8];
    snprintf(moved, sizeof(moved), "%s.gone", f0->real_path);
    ASSERT_INT_EQ(rename(f0->real_path, moved), 0);
    __atomic_store_n(&g_s.parity_valid, 0x2, __ATOMIC_RELEASE);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, N - 1, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);

    journal_done(&j);                   /* worker stopped before the pointer goes */
    g_s.journal = NULL;
    array_close();
    fixture_remove();
}

/* It cannot be written while data is unreadable, and is not put into use. */
static void test_resync_needs_all_data(void)
{
    fixture_root();
    array_open(2, 2);
    lr_file *f0 = add_file(0, "a", 0, 4, 1, 27);
    add_file(1, "b", 0, 4, 1, 28);
    ASSERT_INT_EQ(update_all(4), 0);
    ASSERT_INT_EQ(truncate(g_s.cfg.parity_path[1], 0), 0);
    g_s.parity_valid = 0x1;
    ASSERT_INT_EQ(unlink(f0->real_path), 0);            /* drive 0 "missing" */

    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_s, 50, 1), 0);
    g_s.journal = &j;
    ASSERT_INT_EQ(journal_start(&j), 0);
    nap_ms(400);
    ASSERT_INT_EQ((int)g_s.parity_valid, 0x1);

    /* Level 1 still recovers the missing file. */
    unsigned char got[BS];
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 3, got), 0);

    journal_done(&j);                   /* worker stopped before the pointer goes */
    g_s.journal = NULL;
    array_close();
    fixture_remove();
}

/* ------------------------------------------------------------------ */
/* Block checksums                                                      */
/* ------------------------------------------------------------------ */

static lr_journal g_j;

/* Checksums for the test array: a content path under the root (the files
 * go beside it), the array's ID, and a journal that is not started (the
 * drain is called by hand), all emptied. */
static void sums_setup(void)
{
    snprintf(g_s.cfg.content_paths[0], PATH_MAX, "%s/content", g_root);
    g_s.cfg.content_count = 1;
    snprintf(g_s.array_id, sizeof(g_s.array_id), "%s", TEST_ARRAY);
    ASSERT_INT_EQ(journal_init(&g_j, &g_s, 50, 1), 0);
    g_s.journal = &g_j;
    ASSERT_INT_EQ(sums_open(&g_s, LR_SUMS_RESET), 0);
    ASSERT(g_s.sums != NULL);
}

static void sums_teardown(void)
{
    sums_close(&g_s);
    journal_done(&g_j);
    g_s.journal = NULL;
    g_s.cfg.content_count = 0;
}

/* Overwrite block blk of a real file with junk, as a disk that returns
 * wrong bytes would; nothing is told. */
static void damage(const char *path, uint32_t blk, unsigned char how)
{
    unsigned char junk[BS];
    memset(junk, how, BS);
    int fd = open(path, O_WRONLY);
    ASSERT(fd >= 0);
    ASSERT_INT_EQ(pwrite(fd, junk, 64, (off_t)blk * BS + 100), 64);
    close(fd);
}

/* A write through the mount: new bytes in block blk, and the mark. */
static void rewrite(lr_file *f, uint32_t blk, unsigned char how)
{
    unsigned char buf[BS];
    memset(buf, how, BS);
    int fd = open(f->real_path, O_WRONLY);
    ASSERT(fd >= 0);
    ASSERT_INT_EQ(pwrite(fd, buf, BS, (off_t)blk * BS), BS);
    close(fd);
    journal_mark_dirty_range(&g_j, f->drive_idx, f->parity_pos_start + blk, 1);
}

static uint64_t block_sum(const char *path, uint32_t blk)
{
    unsigned char buf[BS];
    read_real(path, blk, buf);
    return sums_of(buf, BS);
}

/* Update positions 0..npos-1 by hand, as the drain would; returns how many
 * were left alone over a checksum.  If none was, nothing is dirty after. */
static unsigned drain_by_hand(uint32_t npos)
{
    void *fp;
    void **v = lr_alloc_vector((int)(g_s.drive_count + g_ph.levels), BS, &fp);
    unsigned suspects = 0;
    for (uint32_t pos = 0; pos < npos; pos++) {
        int rc = parity_update_position(&g_s, pos, v, NULL);
        if (rc == LR_UPDATE_SUSPECT)
            suspects++;
        else if (rc != 0)
            suspects += 1000;           /* a failure shows in the count */
    }
    free(fp);
    if (!suspects)
        journal_clip(&g_j, 0);
    return suspects;
}

/* The store: entries kept across a reopen, 0 past the end, emptied when
 * the header is another array's; read-only opening creates nothing. */
static void test_sums_store(void)
{
    fixture_root();
    array_open(2, 1);
    sums_setup();

    ASSERT(sums_of("", 0) != 0);
    ASSERT(sums_on(&g_s, 0) && sums_on(&g_s, 1));
    ASSERT(sums_get(&g_s, 1, 5) == 0);
    sums_put(&g_s, 1, 5, 0x1122334455667788ull);
    sums_put(&g_s, 0, 0, 7);
    ASSERT(sums_get(&g_s, 1, 5) == 0x1122334455667788ull);
    ASSERT(sums_get(&g_s, 1, 4) == 0);
    ASSERT(sums_get(&g_s, 1, 1000) == 0);
    ASSERT(sums_get(&g_s, 0, 0) == 7);
    ASSERT(strcmp(sums_state_word(&g_s), "on") == 0);

    sums_close(&g_s);
    ASSERT_INT_EQ(sums_open(&g_s, LR_SUMS_KEEP), 0);
    ASSERT(sums_get(&g_s, 1, 5) == 0x1122334455667788ull);
    sums_close(&g_s);

    /* Another array's: emptied. */
    g_s.array_id[0] = 'f';
    ASSERT_INT_EQ(sums_open(&g_s, LR_SUMS_KEEP), 0);
    ASSERT(sums_get(&g_s, 1, 5) == 0);
    ASSERT(sums_get(&g_s, 0, 0) == 0);
    ASSERT(sums_on(&g_s, 1));
    sums_put(&g_s, 0, 0, 7);
    sums_close(&g_s);

    /* Read-only: a missing file is not made, and nothing is written. */
    char path[PATH_MAX + 32];
    snprintf(path, sizeof(path), "%s.sums.2", g_s.cfg.content_paths[0]);
    ASSERT_INT_EQ(unlink(path), 0);
    ASSERT_INT_EQ(sums_open(&g_s, LR_SUMS_READ), 0);
    ASSERT(!sums_on(&g_s, 1) && sums_on(&g_s, 0));
    ASSERT(access(path, F_OK) != 0);
    sums_put(&g_s, 0, 0, 9);
    ASSERT(sums_get(&g_s, 0, 0) == 7);
    ASSERT(strcmp(sums_state_word(&g_s), "partial") == 0);
    g_s.sums_suspect = 1;
    ASSERT(strcmp(sums_state_word(&g_s), "suspect") == 0);
    g_s.sums_suspect = 0;

    sums_teardown();
    array_close();
    fixture_remove();
}

/* Which drives changed at a position: the one marked, all for
 * LR_ALL_DRIVES; taking clears, putting back restores. */
static void test_touched_sets(void)
{
    fixture_root();
    array_open(3, 1);
    sums_setup();

    lr_dmask m;
    journal_mark_dirty_range(&g_j, 1, 5, 2);
    journal_peek_touched(&g_j, 6, &m);
    ASSERT(dm_test(&m, 1) && dm_count(&m) == 1);
    journal_take_touched(&g_j, 5, &m);
    ASSERT(dm_test(&m, 1) && dm_count(&m) == 1);
    journal_take_touched(&g_j, 5, &m);
    ASSERT(dm_empty(&m));
    lr_dmask back = { { 0 } };
    dm_set(&back, 2);
    journal_put_touched(&g_j, 5, &back);
    journal_peek_touched(&g_j, 5, &m);
    ASSERT(dm_test(&m, 2) && dm_count(&m) == 1);

    journal_mark_dirty_range(&g_j, LR_ALL_DRIVES, 70000, 1);   /* another leaf */
    journal_take_touched(&g_j, 70000, &m);
    ASSERT_INT_EQ(dm_count(&m), 3);
    journal_peek_touched(&g_j, 70000, &m);
    ASSERT(dm_empty(&m));

    sums_teardown();
    array_close();
    fixture_remove();
}

/* The drain computes the checksums of the blocks that changed, and leaves
 * alone a position where one that did not change no longer matches its
 * own; with two levels the damaged block comes back from parity although
 * another drive's block there has changed since. */
static void test_drain_restores_damage(void)
{
    fixture_root();
    array_open(3, 2);
    sums_setup();
    lr_file *f0 = add_file(0, "a", 0, 4, 1, 31);
    lr_file *f1 = add_file(1, "b", 0, 4, 1, 32);
    add_file(2, "c", 0, 3, 1, 33);
    journal_mark_dirty_range(&g_j, LR_ALL_DRIVES, 0, 4);
    ASSERT_INT_EQ(drain_by_hand(4), 0);
    for (uint32_t b = 0; b < 4; b++)
        ASSERT(sums_get(&g_s, 1, b) == block_sum(f1->real_path, b));
    ASSERT(sums_get(&g_s, 2, 3) == 0);          /* no file there */

    unsigned char want[BS], got[BS];
    read_real(f1->real_path, 1, want);
    damage(f1->real_path, 1, 0x5a);
    rewrite(f0, 1, 0xc3);
    ASSERT_INT_EQ(drain_by_hand(4), 1);
    lr_dmask m;
    journal_peek_touched(&g_j, 1, &m);          /* d0 still to be computed */
    ASSERT(dm_test(&m, 0) && dm_count(&m) == 1);

    ASSERT_INT_EQ(parity_fix_position(&g_s, 1), LR_FIX_RESTORED);
    read_real(f1->real_path, 1, got);
    ASSERT(memcmp(want, got, BS) == 0);
    ASSERT_INT_EQ(drain_by_hand(4), 0);
    ASSERT(sums_get(&g_s, 0, 1) == block_sum(f0->real_path, 1));

    /* Parity describes the new block of d0 and the restored one of d1. */
    char moved[PATH_MAX + 8];
    snprintf(moved, sizeof(moved), "%s.gone", f1->real_path);
    ASSERT_INT_EQ(rename(f1->real_path, moved), 0);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 1, 1, got), 0);
    ASSERT(memcmp(want, got, BS) == 0);

    sums_teardown();
    array_close();
    fixture_remove();
}

/* With one level parity cannot restore a damaged block once another
 * drive's block at the position has changed: it is kept as it is, and the
 * drain goes on with it. */
static void test_drain_keeps_unrestorable(void)
{
    fixture_root();
    array_open(2, 1);
    sums_setup();
    lr_file *f0 = add_file(0, "a", 0, 2, 1, 41);
    lr_file *f1 = add_file(1, "b", 0, 2, 1, 42);
    journal_mark_dirty_range(&g_j, LR_ALL_DRIVES, 0, 2);
    ASSERT_INT_EQ(drain_by_hand(2), 0);

    damage(f1->real_path, 0, 0x77);
    unsigned char bad[BS], got[BS];
    read_real(f1->real_path, 0, bad);
    rewrite(f0, 0, 0x11);
    ASSERT_INT_EQ(drain_by_hand(2), 1);
    ASSERT_INT_EQ(parity_fix_position(&g_s, 0), LR_FIX_ACCEPTED);
    ASSERT_INT_EQ(drain_by_hand(2), 0);
    read_real(f1->real_path, 0, got);
    ASSERT(memcmp(bad, got, BS) == 0);
    ASSERT(sums_get(&g_s, 1, 0) == sums_of(bad, BS));

    /* Nothing left to find. */
    lr_scrub_result r;
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 0);
    ASSERT_INT_EQ(r.blocks_damaged, 0);

    sums_teardown();
    array_close();
    fixture_remove();
}

/* A scrub names a damaged block that parity can restore, and a repair puts
 * it back; parity that is wrong alone is rewritten, a checksum that is
 * wrong alone is taken from the data. */
static void test_scrub_damage(void)
{
    fixture_root();
    array_open(3, 1);
    sums_setup();
    add_file(0, "a", 0, 3, 1, 51);
    add_file(1, "b", 0, 3, 1, 52);
    lr_file *f2 = add_file(2, "c", 0, 3, 1, 53);
    journal_mark_dirty_range(&g_j, LR_ALL_DRIVES, 0, 3);
    ASSERT_INT_EQ(drain_by_hand(3), 0);

    unsigned char want[BS], got[BS];
    read_real(f2->real_path, 2, want);
    damage(f2->real_path, 2, 0x99);
    lr_scrub_result r;
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.positions_checked, 3);
    ASSERT_INT_EQ(r.parity_mismatches, 1);
    ASSERT_INT_EQ(r.blocks_damaged, 1);
    ASSERT_INT_EQ(r.blocks_restored, 0);
    read_real(f2->real_path, 2, got);
    ASSERT(memcmp(want, got, BS) != 0);         /* a scrub writes nothing */

    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 1, NULL), 0);
    ASSERT_INT_EQ(r.blocks_damaged, 1);
    ASSERT_INT_EQ(r.blocks_restored, 1);
    ASSERT_INT_EQ(r.parity_fixed, 1);
    ASSERT_INT_EQ(r.read_errors, 0);
    read_real(f2->real_path, 2, got);
    ASSERT(memcmp(want, got, BS) == 0);
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 0);

    /* Parity alone. */
    unsigned char junk[BS];
    memset(junk, 0x3c, BS);
    ASSERT_INT_EQ(pwrite(g_ph.fds[0], junk, BS, LR_PARITY_HDR + BS), BS);
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 1, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 1);
    ASSERT_INT_EQ(r.blocks_damaged, 0);
    ASSERT_INT_EQ(r.parity_fixed, 1);

    /* The checksum alone: data and parity agree. */
    sums_put(&g_s, 0, 1, 12345);
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 1);
    ASSERT_INT_EQ(r.blocks_damaged, 1);
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 1, NULL), 0);
    ASSERT_INT_EQ(r.parity_fixed, 1);
    ASSERT_INT_EQ(r.blocks_restored, 0);
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 0);

    sums_teardown();
    array_close();
    fixture_remove();
}

/* A block rebuilt from a damaged one does not match its checksum: recovery
 * says so rather than hand it out. */
static void test_recover_checks_sum(void)
{
    fixture_root();
    array_open(3, 1);
    sums_setup();
    add_file(0, "a", 0, 2, 1, 61);
    lr_file *f1 = add_file(1, "b", 0, 2, 1, 62);
    add_file(2, "c", 0, 2, 1, 63);
    journal_mark_dirty_range(&g_j, LR_ALL_DRIVES, 0, 2);
    ASSERT_INT_EQ(drain_by_hand(2), 0);

    unsigned char got[BS];
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), 0);
    damage(f1->real_path, 1, 0x42);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 1, got), LR_RECOVER_BAD);
    ASSERT_INT_EQ(parity_recover_block(&g_s, 0, 0, got), 0);

    sums_teardown();
    array_close();
    fixture_remove();
}

/* While the checksums are suspect, a block that does not match is taken as
 * written; a repair that checks everything trusts them again.  Blocks
 * without checksums get them from a scrub where parity agrees. */
static void test_suspect_and_unknown(void)
{
    fixture_root();
    array_open(2, 1);
    lr_file *f0 = add_file(0, "a", 0, 2, 1, 71);
    lr_file *f1 = add_file(1, "b", 0, 2, 1, 72);
    ASSERT_INT_EQ(update_all(2), 0);            /* parity, no checksums yet */
    sums_setup();
    ASSERT(sums_get(&g_s, 0, 0) == 0);

    lr_scrub_result r;
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 0);
    ASSERT(sums_get(&g_s, 0, 0) == block_sum(f0->real_path, 0));
    ASSERT(sums_get(&g_s, 1, 1) == block_sum(f1->real_path, 1));

    g_s.sums_suspect = 1;
    damage(f1->real_path, 0, 0x66);             /* written, unrecorded */
    rewrite(f0, 0, 0x22);
    ASSERT_INT_EQ(drain_by_hand(2), 0);
    ASSERT(sums_get(&g_s, 1, 0) == block_sum(f1->real_path, 0));

    damage(f1->real_path, 1, 0x67);
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 1, NULL), 0);
    ASSERT_INT_EQ(r.blocks_damaged, 1);
    ASSERT_INT_EQ(r.blocks_restored, 0);        /* taken as written */
    ASSERT_INT_EQ(r.parity_fixed, 1);
    ASSERT_INT_EQ(g_s.sums_suspect, 0);         /* every position checked */
    ASSERT_INT_EQ(parity_scrub(&g_s, &r, 0, NULL), 0);
    ASSERT_INT_EQ(r.parity_mismatches, 0);

    sums_teardown();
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
    RUN(test_parity_follows_recorded_size);
    RUN(test_zero_parity_block);
    RUN(test_added_drive_keeps_parity);
    RUN(test_stale_position_refused);
    RUN(test_recover_uses_any_usable_level);
    RUN(test_update_reports_failed_levels);
    RUN(test_check_levels);
    RUN(test_open_does_not_recreate);
    RUN(test_open_checks_header);
    RUN(test_scrub_scope);
    RUN(test_drain_failure_is_per_level);
    RUN(test_failing_level_is_parked);
    RUN(test_resync_writes_new_level);
    RUN(test_resync_needs_all_data);
    RUN(test_flush_not_held_up_by_other_writers);
    RUN(test_full_parity_volume_noticed);
    RUN(test_repair_rewrites_unreadable_parity);
    RUN(test_matrix_full_array_decodable);
    RUN(test_coefficients_known_answer);
    RUN(test_recover_up_to_np_lost);
    RUN(test_scrub_progress_and_stop);
    RUN(test_repair_cannot_write);
    RUN(test_sums_store);
    RUN(test_touched_sets);
    RUN(test_drain_restores_damage);
    RUN(test_drain_keeps_unrestorable);
    RUN(test_scrub_damage);
    RUN(test_recover_checks_sum);
    RUN(test_suspect_and_unknown);
    REPORT();
}
