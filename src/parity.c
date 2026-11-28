#include "parity.h"
#include "journal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* Vector allocator                                                     */
/* ------------------------------------------------------------------ */

/*
 * Single allocation layout:
 *   [ void*[n] pointer array | <pad to 64-byte boundary> | block 0 | block 1 | … ]
 *
 * All block pointers are 64-byte aligned, satisfying ISA-L AVX2 requirements.
 * Free *freeptr (the raw malloc result) to release everything.
 */
void **lr_alloc_vector(int n, uint32_t block_size, void **freeptr)
{
    size_t ptrs_bytes  = (size_t)n * sizeof(void *);
    size_t ptrs_padded = (ptrs_bytes + 63) & ~(size_t)63;
    size_t total       = ptrs_padded + (size_t)n * block_size + 63;

    void *raw = malloc(total);
    if (!raw) {
        *freeptr = NULL;
        return NULL;
    }
    *freeptr = raw;

    /* Align pointer array base to 64 bytes */
    uint8_t *base  = (uint8_t *)(((uintptr_t)raw + 63) & ~(uintptr_t)63);
    void   **v     = (void **)base;
    uint8_t *data  = base + ptrs_padded;

    for (int i = 0; i < n; i++)
        v[i] = data + (size_t)i * block_size;

    return v;
}

/* ------------------------------------------------------------------ */
/* Encoding matrix                                                      */
/* ------------------------------------------------------------------ */

/*
 * Parity level p weights data drive j by 1 / (x_p + y_j) in GF(2^8), with
 * x_p = LR_DRIVE_MAX + p and y_j = j.  The x and y values never coincide
 * (drives use 0..LR_DRIVE_MAX-1, levels the values above), so this is a
 * Cauchy matrix: every square submatrix is invertible, and any np lost
 * drives can be solved for.
 *
 * A coefficient depends only on the level and the drive's own index, not on
 * how many drives or levels are configured.  Appending a data drive (which
 * holds nothing yet, so contributes zeros) or a parity level therefore
 * leaves every existing parity block valid.
 */
void parity_gen_matrix(uint8_t *m, unsigned nd, unsigned np)
{
    memset(m, 0, (size_t)(nd + np) * nd);
    for (unsigned i = 0; i < nd; i++)
        m[i * nd + i] = 1;
    for (unsigned p = 0; p < np; p++)
        for (unsigned j = 0; j < nd; j++)
            m[(nd + p) * nd + j] = gf_inv((uint8_t)((LR_DRIVE_MAX + p) ^ j));
}

/* ------------------------------------------------------------------ */
/* Parity file open / close                                            */
/* ------------------------------------------------------------------ */

int parity_open(lr_parity_handle *ph, const lr_config *cfg)
{
    unsigned nd = cfg->drive_count;
    unsigned np = cfg->parity_levels;
    unsigned i;

    memset(ph, 0, sizeof(*ph));
    ph->block_size = cfg->block_size;
    ph->levels     = np;
    ph->nd         = nd;

    for (i = 0; i < LR_LEV_MAX; i++)
        ph->fds[i] = -1;

    for (i = 0; i < np; i++) {
        ph->fds[i] = open(cfg->parity_path[i], O_RDWR | O_CREAT, 0644);
        if (ph->fds[i] < 0) {
            fprintf(stderr, "parity_open: cannot open '%s': %s\n",
                    cfg->parity_path[i], strerror(errno));
            parity_close(ph);
            return -1;
        }
    }

    if (nd == 0 || np == 0)
        return 0; /* no RAID math needed */

    /* Build (nd+np) x nd Cauchy encoding matrix */
    ph->enc_matrix = malloc((nd + np) * nd);
    if (!ph->enc_matrix) {
        parity_close(ph);
        return -1;
    }
    parity_gen_matrix(ph->enc_matrix, nd, np);

    /* Precompute GF encode tables for the np parity rows */
    ph->gftbls = malloc(32 * nd * np);
    if (!ph->gftbls) {
        parity_close(ph);
        return -1;
    }
    /* Parity rows start at row nd of enc_matrix */
    ec_init_tables((int)nd, (int)np,
                   ph->enc_matrix + nd * nd,
                   ph->gftbls);

    return 0;
}

void parity_close(lr_parity_handle *ph)
{
    unsigned i;
    for (i = 0; i < LR_LEV_MAX; i++) {
        if (ph->fds[i] >= 0) {
            close(ph->fds[i]);
            ph->fds[i] = -1;
        }
    }
    free(ph->enc_matrix);
    free(ph->gftbls);
    ph->enc_matrix = NULL;
    ph->gftbls     = NULL;
}

/* ------------------------------------------------------------------ */
/* Block I/O                                                            */
/* ------------------------------------------------------------------ */

int parity_read_block(lr_parity_handle *ph, unsigned lev, uint32_t pos,
                      void *buf)
{
    if (lev >= ph->levels || ph->fds[lev] < 0)
        return -1;

    off_t   offset = (off_t)pos * ph->block_size;
    ssize_t n      = pread(ph->fds[lev], buf, ph->block_size, offset);
    if (n != (ssize_t)ph->block_size) {
        if (n >= 0)
            memset((char *)buf + n, 0, ph->block_size - n); /* sparse read */
        else
            return -1;
    }
    return 0;
}

int parity_write_block(lr_parity_handle *ph, unsigned lev, uint32_t pos,
                       const void *buf)
{
    if (lev >= ph->levels || ph->fds[lev] < 0)
        return -1;

    off_t   offset = (off_t)pos * ph->block_size;
    ssize_t n      = pwrite(ph->fds[lev], buf, ph->block_size, offset);
    if (n != (ssize_t)ph->block_size)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Data block read                                                      */
/* ------------------------------------------------------------------ */

/*
 * Read drive d's block at parity position pos into buf (block_size bytes).
 *
 * Returns 0 with the block's contents: zeros where no file covers the
 * position, and zero padding after the end of the file's recorded size.
 * Returns -1 when the position index says data is there but it cannot be
 * read in full (the drive is missing, the read failed, or the real file is
 * shorter than its recorded size, as while it is being rebuilt).  Callers
 * must not stand zeros in for such a block: parity computed that way no
 * longer describes the data that is supposed to be there.
 *
 * Caller holds state_lock.
 */
static int read_data_block(lr_state *s, unsigned d, uint32_t pos, void *buf)
{
    uint32_t bs = s->cfg.block_size;
    lr_file *f  = state_find_file_at_pos(s, d, pos);

    if (!f) {
        memset(buf, 0, bs);
        return 0;
    }

    off_t  offset = (off_t)(pos - f->parity_pos_start) * bs;
    size_t want   = 0;
    if ((off_t)f->size > offset) {
        off_t left = (off_t)f->size - offset;
        want = left < (off_t)bs ? (size_t)left : bs;
    }
    if (want == 0) {
        memset(buf, 0, bs);
        return 0;
    }

    int fd = open(f->real_path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = pread(fd, buf, bs, offset);
    close(fd);
    if (n < (ssize_t)want)
        return -1;
    if (n < (ssize_t)bs)
        memset((char *)buf + n, 0, bs - (size_t)n);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Parity update                                                        */
/* ------------------------------------------------------------------ */

int parity_update_position(lr_state *s, uint32_t pos, void **scratch_v)
{
    unsigned d;
    unsigned nd         = s->drive_count;
    unsigned np         = s->parity ? s->parity->levels : 0;
    uint32_t block_size = s->cfg.block_size;

    if (np == 0 || !s->parity)
        return 0;

    /* Fill data slots scratch_v[0..nd-1].  If any block is unreadable the
     * stored parity is left alone: it is the only description of that block
     * there is, and the caller keeps the position marked stale. */
    for (d = 0; d < nd; d++) {
        if (read_data_block(s, d, pos, scratch_v[d]) != 0)
            return -1;
    }

    /* Compute parity into scratch_v[nd..nd+np-1] */
    ec_encode_data((int)block_size, (int)nd, (int)np,
                   s->parity->gftbls,
                   (uint8_t **)scratch_v,
                   (uint8_t **)scratch_v + nd);

    /* Write parity blocks */
    int write_err = 0;
    for (unsigned p = 0; p < np; p++) {
        if (parity_write_block(s->parity, p, pos, scratch_v[nd + p]) != 0)
            write_err = 1;
    }
    return write_err ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Block recovery                                                       */
/* ------------------------------------------------------------------ */

int parity_recover_block(lr_state *s, unsigned drive_idx, uint32_t pos,
                         void *out_buf)
{
    if (!s->parity || s->parity->levels == 0 || drive_idx >= s->drive_count)
        return -1;

    /* Parity that is waiting to be recomputed, or could not be, describes
     * blocks that have since changed: decoding with it returns garbage. */
    if (s->journal && journal_position_stale(s->journal, pos))
        return LR_RECOVER_STALE;

    unsigned nd         = s->drive_count;
    unsigned np         = s->parity->levels;
    uint32_t block_size = s->cfg.block_size;

    void *freeptr = NULL;
    void **v = lr_alloc_vector((int)(nd + np), block_size, &freeptr);
    if (!v)
        return -1;

    /* failed[] is maintained in sorted order (required by ISA-L decode) */
    int failed[LR_LEV_MAX];
    int nfailed = 1;
    failed[0] = (int)drive_idx;
    memset(v[drive_idx], 0, block_size);

    /* Read all surviving data drives */
    for (unsigned d = 0; d < nd; d++) {
        if (d == drive_idx)
            continue;

        int ok = read_data_block(s, d, pos, v[d]) == 0;

        if (!ok) {
            if (nfailed >= (int)np) {
                free(freeptr);
                return -1;
            }
            /* Insert d into failed[] in sorted order */
            int i = nfailed - 1;
            while (i >= 0 && failed[i] > (int)d) {
                failed[i + 1] = failed[i];
                i--;
            }
            failed[i + 1] = (int)d;
            nfailed++;
            memset(v[d], 0, block_size);
        }
    }

    /* Read the nfailed lowest parity levels */
    for (int p = 0; p < nfailed; p++) {
        if (parity_read_block(s->parity, (unsigned)p, pos, v[nd + p]) != 0) {
            free(freeptr);
            return -1;
        }
    }

    /*
     * Build the nd×nd decode submatrix from:
     *   - surviving data drives (identity rows of enc_matrix)
     *   - nfailed parity rows
     * Then invert to get decode coefficients.
     */
    uint8_t *enc_matrix = s->parity->enc_matrix;

    uint8_t *dec_matrix = malloc(nd * nd);
    uint8_t *inv_matrix = malloc(nd * nd);
    uint8_t *dec_tbls   = malloc(32 * nd * (unsigned)nfailed);
    if (!dec_matrix || !inv_matrix || !dec_tbls) {
        free(dec_matrix); free(inv_matrix); free(dec_tbls);
        free(freeptr);
        return -1;
    }

    /* Surviving rows: non-failed data drives (in order) + nfailed parity rows */
    int si = 0, fi = 0;
    int surv_rows[LR_DRIVE_MAX];
    for (int d = 0; d < (int)nd; d++) {
        if (fi < nfailed && d == failed[fi]) { fi++; continue; }
        surv_rows[si++] = d;
    }
    for (int p = 0; p < nfailed; p++)
        surv_rows[si++] = (int)nd + p;

    for (int i = 0; i < (int)nd; i++)
        memcpy(dec_matrix + i * nd, enc_matrix + surv_rows[i] * nd, nd);

    if (gf_invert_matrix(dec_matrix, inv_matrix, (int)nd) != 0) {
        free(dec_matrix); free(inv_matrix); free(dec_tbls);
        free(freeptr);
        return -1;
    }

    /* Extract decode rows for each failed drive */
    uint8_t *decode_rows = malloc((unsigned)nfailed * nd);
    if (!decode_rows) {
        free(dec_matrix); free(inv_matrix); free(dec_tbls);
        free(freeptr);
        return -1;
    }
    for (int i = 0; i < nfailed; i++)
        memcpy(decode_rows + i * nd, inv_matrix + failed[i] * nd, nd);

    ec_init_tables((int)nd, nfailed, decode_rows, dec_tbls);
    free(decode_rows);

    /* Collect surviving input pointers (same order as surv_rows) */
    uint8_t *src[LR_DRIVE_MAX];
    si = 0; fi = 0;
    for (int d = 0; d < (int)nd; d++) {
        if (fi < nfailed && d == failed[fi]) { fi++; continue; }
        src[si++] = (uint8_t *)v[d];
    }
    for (int p = 0; p < nfailed; p++)
        src[si++] = (uint8_t *)v[nd + p];

    /* Output: one pointer per failed drive */
    uint8_t *dst[LR_LEV_MAX];
    for (int i = 0; i < nfailed; i++)
        dst[i] = (uint8_t *)v[failed[i]];

    ec_encode_data((int)block_size, (int)nd, nfailed, dec_tbls, src, dst);

    memcpy(out_buf, v[drive_idx], block_size);

    free(dec_matrix);
    free(inv_matrix);
    free(dec_tbls);
    free(freeptr);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Scrub                                                                */
/* ------------------------------------------------------------------ */

int parity_scrub(lr_state *s, lr_scrub_result *result, int repair)
{
    memset(result, 0, sizeof(*result));

    if (!s->parity || s->parity->levels == 0)
        return 0;

    unsigned nd         = s->drive_count;
    unsigned np         = s->parity->levels;
    uint32_t block_size = s->cfg.block_size;

    /*
     * Allocate: nd data + np computed-parity + np stored-parity slots.
     * ec_encode_data writes into v[nd..nd+np-1]; stored parity goes into
     * v[nd+np..nd+2*np-1] for byte-for-byte comparison.
     */
    void *freeptr = NULL;
    void **v = lr_alloc_vector((int)(nd + 2 * np), block_size, &freeptr);
    if (!v)
        return -1;

    pthread_rwlock_rdlock(&s->state_lock);
    uint32_t max_pos = 0;
    for (unsigned d = 0; d < s->drive_count; d++) {
        if (s->drives[d].pos_alloc.next_free > max_pos)
            max_pos = s->drives[d].pos_alloc.next_free;
    }
    pthread_rwlock_unlock(&s->state_lock);

    for (uint32_t pos = 0; pos < max_pos; pos++) {
        pthread_rwlock_rdlock(&s->state_lock);

        int read_err = 0;
        for (unsigned d = 0; d < nd && !read_err; d++) {
            if (read_data_block(s, d, pos, v[d]) != 0)
                read_err = 1;
        }

        pthread_rwlock_unlock(&s->state_lock);

        result->positions_checked++;

        if (read_err) {
            result->read_errors++;
            continue;
        }

        /* Compute expected parity into v[nd..nd+np-1] */
        ec_encode_data((int)block_size, (int)nd, (int)np,
                       s->parity->gftbls,
                       (uint8_t **)v,
                       (uint8_t **)v + nd);

        /* Read stored parity into v[nd+np..nd+2*np-1] and compare */
        int mismatch        = 0;
        int parity_read_err = 0;
        for (unsigned p = 0; p < np; p++) {
            if (parity_read_block(s->parity, p, pos, v[nd + np + p]) != 0) {
                parity_read_err = 1;
                break;
            }
            if (memcmp(v[nd + p], v[nd + np + p], block_size) != 0)
                mismatch = 1;
        }

        if (parity_read_err) {
            result->read_errors++;
        } else if (mismatch) {
            result->parity_mismatches++;
            if (repair) {
                int write_err = 0;
                for (unsigned p = 0; p < np; p++) {
                    if (parity_write_block(s->parity, p, pos, v[nd + p]) != 0)
                        write_err = 1;
                }
                if (!write_err)
                    result->parity_fixed++;
            }
        }
    }

    free(freeptr);
    return 0;
}
