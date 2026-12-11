#define _GNU_SOURCE          /* fallocate, SEEK_DATA */
#include "parity.h"
#include "dcall.h"
#include "journal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <linux/falloc.h>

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
/* The coefficients, and so all parity on disk, depend on this value. */
_Static_assert(LR_DRIVE_MAX == 250, "parity coefficients depend on LR_DRIVE_MAX");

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

static int write_header(int fd, const char *array_id, unsigned level,
                        uint32_t block_size)
{
    char hdr[LR_PARITY_HDR];
    memset(hdr, 0, sizeof(hdr));
    snprintf(hdr, sizeof(hdr),
             "liveraid parity\nversion: 1\narray: %s\nlevel: %u\n"
             "blocksize: %u\n", array_id, level, block_size);
    size_t done = 0;
    while (done < sizeof(hdr)) {
        ssize_t n = pwrite(fd, hdr + done, sizeof(hdr) - done, (off_t)done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return fsync(fd);
}

/*
 * Check (or, for a new file, write) the header of parity level `level`
 * (1-based).  Returns 0, -1 when the header cannot be written (the level is
 * then left out), or LR_PARITY_REFUSE.
 */
static int check_header(int fd, const char *path, const char *array_id,
                        unsigned level, uint32_t block_size)
{
    struct stat st;
    if (fstat(fd, &st) != 0)
        return -1;
    /* Parity reveals data: whoever can read it can read every file whose
     * block is alone at a position.  Keep it to the owner. */
    if (st.st_mode & 077)
        fchmod(fd, st.st_mode & 0700);

    char hdr[LR_PARITY_HDR + 1];
    ssize_t got = 0;
    if (st.st_size > 0) {
        got = pread(fd, hdr, LR_PARITY_HDR, 0);
        if (got < 0) {
            fprintf(stderr, "parity_open: cannot read the header of '%s': %s\n",
                    path, strerror(errno));
            return -1;
        }
    }
    hdr[got > 0 ? got : 0] = '\0';

    if (st.st_size == 0 ||
        (st.st_size <= LR_PARITY_HDR && strncmp(hdr, "liveraid parity\n", 16) == 0)) {
        /* New, or a parity file with nothing after its header (an array
         * that never held data, or a header that was being written when we
         * stopped): nothing is lost by writing it again. */
        if (write_header(fd, array_id, level, block_size) != 0) {
            fprintf(stderr, "parity_open: cannot write the header of '%s': %s\n",
                    path, strerror(errno));
            return -1;
        }
        return 0;
    }

    if (strncmp(hdr, "liveraid parity\n", 16) != 0) {
        fprintf(stderr,
                "parity_open: '%s' is not a liveraid parity file (or was "
                "written by an older version).  Move it out of the way to "
                "start this level over.\n", path);
        return LR_PARITY_REFUSE;
    }
    unsigned ver = 0, lev = 0, bs = 0;
    char arr[64] = "";
    const char *q;
    if ((q = strstr(hdr, "\nversion: "))   != NULL) sscanf(q + 10, "%u", &ver);
    if ((q = strstr(hdr, "\narray: "))     != NULL) sscanf(q + 8, "%63s", arr);
    if ((q = strstr(hdr, "\nlevel: "))     != NULL) sscanf(q + 8, "%u", &lev);
    if ((q = strstr(hdr, "\nblocksize: ")) != NULL) sscanf(q + 12, "%u", &bs);

    if (ver != 1) {
        fprintf(stderr, "parity_open: '%s' is parity format version %u; this "
                        "liveraid understands version 1\n", path, ver);
        return LR_PARITY_REFUSE;
    }
    if (strcmp(arr, array_id) != 0) {
        fprintf(stderr,
                "parity_open: '%s' belongs to another liveraid array.  Is the "
                "right disk mounted there?  If that array is gone, remove the "
                "file to start this level over.\n", path);
        return LR_PARITY_REFUSE;
    }
    if (lev != level) {
        fprintf(stderr,
                "parity_open: '%s' holds parity level %u of this array but is "
                "configured as level %u.  Were the parity paths (or disks) "
                "exchanged?\n", path, lev, level);
        return LR_PARITY_REFUSE;
    }
    if (bs != block_size) {
        fprintf(stderr, "parity_open: '%s' was written with blocksize %u, the "
                        "config says %u\n", path, bs, block_size);
        return LR_PARITY_REFUSE;
    }
    return 0;
}

int parity_open(lr_parity_handle *ph, const lr_config *cfg,
                const char *array_id, unsigned must_exist)
{
    unsigned nd = cfg->drive_count;
    unsigned np = cfg->parity_levels;
    unsigned i;

    memset(ph, 0, sizeof(*ph));
    ph->block_size = cfg->block_size;
    ph->levels     = np;

    for (i = 0; i < LR_LEV_MAX; i++)
        ph->fds[i] = -1;

    for (i = 0; i < np; i++) {
        /* A level the array already has is never created here.  If its file
         * is not there, the likeliest reason is that the parity disk is not
         * mounted, and a new, empty file in the directory underneath would
         * then be read as parity. */
        int flags = O_RDWR | O_CLOEXEC | (i < must_exist ? 0 : O_CREAT);
        int fd = open(cfg->parity_path[i], flags, 0600);
        if (fd < 0) {
            fprintf(stderr, "parity_open: cannot open parity level %u ('%s'): "
                            "%s\n", i + 1, cfg->parity_path[i], strerror(errno));
            continue;
        }
        /* Two levels in one file (through a link, or a path spelled two
         * ways) would overwrite each other. */
        struct stat st;
        int alias = -1;
        if (fstat(fd, &st) == 0)
            for (unsigned k = 0; k < i; k++) {
                struct stat ost;
                if (ph->fds[k] >= 0 && fstat(ph->fds[k], &ost) == 0 &&
                    ost.st_dev == st.st_dev && ost.st_ino == st.st_ino)
                    alias = (int)k;
            }
        if (alias >= 0) {
            fprintf(stderr, "parity_open: parity levels %d and %u are the "
                            "same file ('%s')\n", alias + 1, i + 1,
                    cfg->parity_path[i]);
            close(fd);
            parity_close(ph);
            return LR_PARITY_REFUSE;
        }
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
            fprintf(stderr, "parity_open: parity file '%s' is in use by "
                            "another process (another array?)\n",
                    cfg->parity_path[i]);
            close(fd);
            parity_close(ph);
            return LR_PARITY_REFUSE;
        }
        int rc = check_header(fd, cfg->parity_path[i], array_id, i + 1,
                              cfg->block_size);
        if (rc == LR_PARITY_REFUSE) {
            close(fd);
            parity_close(ph);
            return LR_PARITY_REFUSE;
        }
        if (rc != 0) {
            close(fd);
            continue;
        }
        ph->fds[i] = fd;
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

uint32_t parity_open_mask(const lr_parity_handle *ph)
{
    uint32_t m = 0;
    for (unsigned i = 0; i < ph->levels; i++)
        if (ph->fds[i] >= 0)
            m |= 1u << i;
    return m;
}

int64_t parity_level_size(const lr_parity_handle *ph, unsigned lev)
{
    struct stat st;
    if (lev >= ph->levels || ph->fds[lev] < 0 || fstat(ph->fds[lev], &st) != 0)
        return -1;
    return st.st_size > LR_PARITY_HDR ? (int64_t)st.st_size - LR_PARITY_HDR : 0;
}

uint32_t parity_check_levels(lr_state *s, int quiet)
{
    lr_parity_handle *ph = s->parity;
    if (!ph)
        return 0;

    uint32_t max_pos = 0;
    for (unsigned d = 0; d < s->drive_count; d++)
        if (s->drives[d].pos_alloc.next_free > max_pos)
            max_pos = s->drives[d].pos_alloc.next_free;

    uint32_t open_mask = parity_open_mask(ph);
    uint32_t all       = ph->levels >= 32 ? 0xFFFFFFFFu : (1u << ph->levels) - 1;

    /* An array with nothing in it has nothing to be out of date with. */
    if (!s->content_loaded || max_pos == 0)
        return open_mask;

    uint32_t valid = s->parity_valid & all;

    if (s->drive_order_changed)
        valid = 0;

    for (unsigned p = 0; p < ph->levels; p++) {
        uint32_t bit = 1u << p;
        if (!(valid & bit)) {
            if (!quiet && (open_mask & bit) && !s->drive_order_changed)
                fprintf(stderr, "liveraid: parity level %u is not initialised "
                                "and will be written in full\n", p + 1);
            continue;
        }
        if (!(open_mask & bit)) {
            if (!quiet)
                fprintf(stderr,
                        "liveraid: WARNING: parity level %u is unavailable.  "
                        "It is not used or updated, and will be rewritten in "
                        "full once its file is back.\n", p + 1);
            valid &= ~bit;
        } else if (parity_level_size(ph, p) == 0) {
            /* Every drained position has been written, so an empty file
             * under an array that holds data is a new one (a replaced
             * parity disk), not this level's parity. */
            if (!quiet)
                fprintf(stderr,
                        "liveraid: parity level %u ('%s') is empty although "
                        "the array holds data; it will be written in full\n",
                        p + 1, s->cfg.parity_path[p]);
            valid &= ~bit;
        }
    }
    return valid;
}

uint32_t parity_sync(lr_parity_handle *ph)
{
    uint32_t failed = 0;
    for (unsigned i = 0; i < ph->levels && i < LR_LEV_MAX; i++) {
        if (ph->fds[i] < 0)
            continue;
        if (fdatasync(ph->fds[i]) != 0) {
            failed |= 1u << i;
            parity_note_errno(ph, i, errno);
        }
    }
    return failed;
}

/* Room enough to be worth trying again: some blocks' worth, and not just
 * the reserve the filesystem keeps back. */
#define LR_PARITY_SPACE_MIN (64ull << 20)

int parity_has_space(const lr_parity_handle *ph)
{
    for (unsigned i = 0; i < ph->levels && i < LR_LEV_MAX; i++) {
        if (ph->fds[i] < 0)
            continue;
        struct statvfs sv;
        if (fstatvfs(ph->fds[i], &sv) != 0)
            return 0;
        uint64_t avail = (uint64_t)sv.f_bavail * sv.f_frsize;
        uint64_t want  = LR_PARITY_SPACE_MIN + 16ull * ph->block_size;
        if (avail < want)
            return 0;
    }
    return 1;
}

void parity_close(lr_parity_handle *ph)
{
    unsigned i;
    /* Normally a no-op: the journal syncs after every drain. */
    parity_sync(ph);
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

    off_t  offset = LR_PARITY_HDR + (off_t)pos * ph->block_size;
    size_t done   = 0;

    /* A short count is not the end of the file until a read returns 0: a
     * buffered pread that runs into an unreadable region returns the bytes
     * before it and only then the error. */
    while (done < ph->block_size) {
        ssize_t n = pread(ph->fds[lev], (char *)buf + done,
                          ph->block_size - done, offset + (off_t)done);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n == 0)
            break;
        if (errno == EINTR)
            continue;
        return -1;
    }
    if (done == ph->block_size)
        return 0;

    /* The block lies (partly) past the end of the parity file: it has never
     * been written.  The caller decides what that means. */
    memset((char *)buf + done, 0, ph->block_size - done);
    return 1;
}

int parity_write_block(lr_parity_handle *ph, unsigned lev, uint32_t pos,
                       const void *buf)
{
    if (lev >= ph->levels || ph->fds[lev] < 0) {
        errno = EBADF;
        return -1;
    }

    off_t  offset = LR_PARITY_HDR + (off_t)pos * ph->block_size;
    size_t done   = 0;

    /* A block of zeros (the position holds nothing, or only holes) is kept
     * as a hole: parity space then follows the data rather than the
     * positions, as it does for sparse files.  Its last byte is written, so
     * that the block is inside the file: a block past the end reads as
     * never written.  Where holes cannot be punched it is written out. */
    const unsigned char *b = buf;
    if (ph->block_size > 1 && b[0] == 0 &&
        memcmp(b, b + 1, ph->block_size - 1) == 0 &&
        fallocate(ph->fds[lev], FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                  offset, ph->block_size - 1) == 0) {
        done = ph->block_size - 1;
    }

    while (done < ph->block_size) {
        ssize_t n = pwrite(ph->fds[lev], (const char *)buf + done,
                           ph->block_size - done, offset + (off_t)done);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n == 0)
            errno = ENOSPC;
        if (errno == ENOSPC || errno == EDQUOT)
            __atomic_store_n(&ph->nospace, 1, __ATOMIC_RELAXED);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Data block read                                                      */
/* ------------------------------------------------------------------ */

/*
 * Drive d's block at parity position pos, in two steps: block_src_find,
 * under state_lock, says where it is (a copy of the real path, the offset
 * and the bytes the record covers); block_src_read reads it, needing no
 * lock, so that a drive that hangs holds up only the thread reading it.
 *
 * A block reads as zeros where no file covers the position, and with zero
 * padding after the end of the file's recorded size.  It cannot be read
 * when the position index says data is there but it cannot be had in full
 * (the drive is missing, the read failed, or the real file is shorter than
 * its recorded size, as while it is being rebuilt).  Callers must not stand
 * zeros in for such a block: parity computed that way no longer describes
 * the data that is supposed to be there.
 */
typedef struct {
    char   *path;       /* heap; NULL: zeros, or unreadable if absent */
    off_t   offset;
    size_t  want;       /* bytes the record covers, 1..block_size */
    int     absent;     /* the drive is missing */
} block_src;

/* Caller holds state_lock.  -1 if memory ran out. */
static int block_src_find(lr_state *s, unsigned d, uint32_t pos, block_src *b)
{
    uint32_t bs = s->cfg.block_size;
    lr_file *f  = state_find_file_at_pos(s, d, pos);

    memset(b, 0, sizeof(*b));
    if (!f)
        return 0;
    off_t offset = (off_t)(pos - f->parity_pos_start) * bs;
    if ((off_t)f->size <= offset)
        return 0;
    off_t left = (off_t)f->size - offset;
    b->offset = offset;
    b->want   = left < (off_t)bs ? (size_t)left : bs;
    if (state_drive_absent(s, d)) {
        b->absent = 1;
        return 0;
    }
    return (b->path = strdup(f->real_path)) ? 0 : -1;
}

static int block_src_same(const block_src *a, const block_src *b)
{
    if (a->absent != b->absent || a->offset != b->offset || a->want != b->want)
        return 0;
    if (!a->path || !b->path)
        return a->path == b->path;
    return strcmp(a->path, b->path) == 0;
}

/* 0 with the block in buf (block_size bytes), or -1.  Through the drive's
 * pool (dcall.h): a drive that hangs makes it fail after drive_timeout,
 * and is treated as missing from then on. */
static int block_src_read(lr_state *s, unsigned d, const block_src *b,
                          void *buf)
{
    uint32_t bs = s->cfg.block_size;
    if (b->absent)
        return -1;
    if (!b->path) {
        memset(buf, 0, bs);
        return 0;
    }
    return dc_read_block(s, d, b->path, b->offset, b->want, buf, bs);
}

/* Both steps at once.  Caller holds state_lock. */
static int read_data_block(lr_state *s, unsigned d, uint32_t pos, void *buf)
{
    block_src b;
    if (block_src_find(s, d, pos, &b) != 0)
        return -1;
    int rc = block_src_read(s, d, &b, buf);
    free(b.path);
    return rc;
}

#define READ_POSITION_TRIES 3

/*
 * Read position pos of every drive into v[0..nd-1].  Caller holds neither
 * state_lock nor anything ordered after it; the function takes it (shared)
 * only to find the blocks.
 *
 * Between finding a block and reading it, what the position holds can
 * change.  A change to its contents or to which file covers it (a write,
 * truncate, unlink, or positions moving) marks the position dirty when it
 * is made, so parity computed from the older bytes is redone at the next
 * drain.  A rename does not: the file still covers the position, but at a
 * new path, and a new file could be at the old one.  So the reads count
 * only if s->path_seq has not moved by the time they are done (every file
 * opened before then is the one that was found).  A read that fails is
 * looked up again: if the block has moved (a rename, truncate or unlink in
 * between), all are read again; if not, the block is unreadable.  After
 * READ_POSITION_TRIES the blocks are read under the lock, as a last resort
 * that cannot be raced.
 *
 * Returns 0, or -1 when a block that should be there cannot be read (or
 * memory ran out).
 */
static int read_position(lr_state *s, uint32_t pos, void **v)
{
    unsigned  nd = s->drive_count;
    block_src src[LR_DRIVE_MAX];

    for (int tries = 0; tries < READ_POSITION_TRIES; tries++) {
        int oom = 0;
        pthread_rwlock_rdlock(&s->state_lock);
        uint64_t seq = __atomic_load_n(&s->path_seq, __ATOMIC_SEQ_CST);
        for (unsigned d = 0; d < nd; d++)
            if (!oom && block_src_find(s, d, pos, &src[d]) != 0)
                oom = 1;
            else if (oom)
                memset(&src[d], 0, sizeof(src[d]));
        pthread_rwlock_unlock(&s->state_lock);

        unsigned bad = nd;
        for (unsigned d = 0; d < nd && !oom && bad == nd; d++)
            if (block_src_read(s, d, &src[d], v[d]) != 0)
                bad = d;
        int moved = __atomic_load_n(&s->path_seq, __ATOMIC_SEQ_CST) != seq;

        int again = moved;
        if (!oom && !moved && bad < nd) {
            block_src now;
            pthread_rwlock_rdlock(&s->state_lock);
            int found = block_src_find(s, bad, pos, &now) == 0;
            pthread_rwlock_unlock(&s->state_lock);
            again = found && !block_src_same(&src[bad], &now);
            free(now.path);
        }
        for (unsigned d = 0; d < nd; d++)
            free(src[d].path);
        if (oom)
            return -1;
        if (!again)
            return bad < nd ? -1 : 0;
    }

    int rc = 0;
    pthread_rwlock_rdlock(&s->state_lock);
    for (unsigned d = 0; d < nd && rc == 0; d++)
        rc = read_data_block(s, d, pos, v[d]);
    pthread_rwlock_unlock(&s->state_lock);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Parity update                                                        */
/* ------------------------------------------------------------------ */

int parity_update_position(lr_state *s, uint32_t pos, void **scratch_v,
                           uint32_t *failed_levels)
{
    unsigned nd         = s->drive_count;
    unsigned np         = s->parity ? s->parity->levels : 0;
    uint32_t block_size = s->cfg.block_size;

    if (failed_levels)
        *failed_levels = 0;

    if (np == 0 || !s->parity)
        return 0;

    /* Fill data slots scratch_v[0..nd-1].  If any block is unreadable the
     * stored parity is left alone: it is the only description of that block
     * there is, and the caller keeps the position marked stale. */
    if (read_position(s, pos, scratch_v) != 0)
        return -1;

    /* Compute parity into scratch_v[nd..nd+np-1] */
    ec_encode_data((int)block_size, (int)nd, (int)np,
                   s->parity->gftbls,
                   (uint8_t **)scratch_v,
                   (uint8_t **)scratch_v + nd);

    /* Write every level that is open.  One level failing says nothing about
     * the others: the caller takes that level out of use instead of treating
     * the position as stale everywhere. */
    for (unsigned p = 0; p < np; p++) {
        if (s->parity->fds[p] < 0)
            continue;
        if (parity_write_block(s->parity, p, pos, scratch_v[nd + p]) != 0) {
            if (failed_levels)
                *failed_levels |= 1u << p;
            parity_note_errno(s->parity, p, errno);
        }
    }
    return 0;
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
     * blocks that have since changed: decoding with it returns garbage.
     * Where only some levels missed their write, the others are current. */
    uint32_t stale = s->journal ? journal_stale_levels(s->journal, pos) : 0;
    if (stale == JOURNAL_ALL_LEVELS)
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

    /* Take nfailed parity levels that can be used: valid (initialised and
     * kept up to date) and readable in full at this position.  Any rows of
     * the Cauchy matrix decode, so a level that is out of use or unreadable
     * is simply passed over for the next one.  A block that lies past the
     * end of a parity file was never written and is not taken as zeros. */
    uint32_t valid = __atomic_load_n(&s->parity_valid, __ATOMIC_RELAXED);
    int lvl[LR_LEV_MAX];
    int nlvl = 0;
    for (unsigned p = 0; p < np && nlvl < nfailed; p++) {
        if (!(valid & (1u << p)) || (stale & (1u << p)))
            continue;
        if (parity_read_block(s->parity, p, pos, v[nd + nlvl]) != 0)
            continue;
        lvl[nlvl++] = (int)p;
    }
    if (nlvl < nfailed) {
        free(freeptr);
        return stale ? LR_RECOVER_STALE : -1;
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
        surv_rows[si++] = (int)nd + lvl[p];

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

/* Name a mismatching position and the files that hold it, so whoever reads
 * the log can judge which side is wrong: there are no data checksums, and a
 * repair makes parity agree with the data as read.  At most SCRUB_LIST
 * positions a run.  Caller holds parity_lock, not state_lock. */
#define SCRUB_LIST 100

static void report_mismatch(lr_state *s, uint32_t pos, uint32_t levels,
                            int repair, uint32_t *listed)
{
    const char *who = repair ? "repair" : "scrub";
    if (*listed >= SCRUB_LIST) {
        if (*listed == SCRUB_LIST)
            fprintf(stderr, "%s: more mismatching positions; not listed\n", who);
        (*listed)++;
        return;
    }
    (*listed)++;

    char lv[3 * LR_LEV_MAX + 1] = "";
    for (unsigned p = 0; p < LR_LEV_MAX; p++)
        if (levels & (1u << p))
            snprintf(lv + strlen(lv), sizeof(lv) - strlen(lv), "%s%u",
                     lv[0] ? "," : "", p + 1);
    int several = (levels & (levels - 1)) != 0;
    fprintf(stderr, "%s: parity level%s %s differ%s at position %u; data there:",
            who, several ? "s" : "", lv, several ? "" : "s", pos);
    int any = 0;
    pthread_rwlock_rdlock(&s->state_lock);
    for (unsigned d = 0; d < s->drive_count; d++) {
        lr_file *f = state_find_file_at_pos(s, d, pos);
        if (f) {
            fprintf(stderr, " %s:%s", s->drives[d].name, f->vpath);
            any = 1;
        }
    }
    pthread_rwlock_unlock(&s->state_lock);
    fprintf(stderr, "%s\n", any ? "" : " (none)");
}

int parity_scrub(lr_state *s, lr_scrub_result *result, int repair,
                 const volatile int *stop)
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

    int stopped = 0;
    uint32_t listed = 0;
    __atomic_store_n(&s->scrub_cancel, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s->scrub_pos, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s->scrub_end, max_pos, __ATOMIC_RELAXED);
    for (uint32_t pos = 0; pos < max_pos; pos++) {
        if ((stop && __atomic_load_n(stop, __ATOMIC_ACQUIRE)) ||
            __atomic_load_n(&s->scrub_cancel, __ATOMIC_ACQUIRE)) {
            stopped = 1;
            break;
        }
        __atomic_store_n(&s->scrub_pos, pos, __ATOMIC_RELAXED);

        /* Only levels in use are checked: one that is waiting to be
         * rewritten in full is known not to match, and the resync deals
         * with it. */
        uint32_t valid = __atomic_load_n(&s->parity_valid, __ATOMIC_RELAXED);

        /* Exclusive against the drain for this one position, from the data
         * reads to the repair write.  Otherwise a drain could write parity
         * for newer data in between, and the repair would put the older
         * parity back over it with nothing left to say the position is
         * stale. */
        pthread_rwlock_wrlock(&s->parity_lock);

        int read_err = read_position(s, pos, v) != 0;

        result->positions_checked++;

        if (read_err) {
            pthread_rwlock_unlock(&s->parity_lock);
            result->read_errors++;
            continue;
        }

        /* Compute expected parity into v[nd..nd+np-1] */
        ec_encode_data((int)block_size, (int)nd, (int)np,
                       s->parity->gftbls,
                       (uint8_t **)v,
                       (uint8_t **)v + nd);

        /* Read stored parity into v[nd+np..nd+2*np-1] and compare.  A block
         * past the end of the parity file reads as zeros here, so parity
         * that was never written shows up as a mismatch and can be
         * repaired. */
        uint32_t mismatch = 0;
        uint32_t unread   = 0;   /* levels whose stored block could not be read */
        for (unsigned p = 0; p < np; p++) {
            if (!(valid & (1u << p)))
                continue;
            int r = parity_read_block(s->parity, p, pos, v[nd + np + p]);
            if (r < 0) {
                unread |= 1u << p;
                continue;
            }
            /* A block the file does not hold counts as a mismatch even if
             * zeros happen to be right: recovery will not read it. */
            if (r > 0 || memcmp(v[nd + p], v[nd + np + p], block_size) != 0)
                mismatch |= 1u << p;
        }

        /* An unreadable parity block (a bad sector, say) is a read error to
         * a scrub.  A repair writes the parity it has just computed over
         * it, which is what makes the sector good again; until then
         * recovery at this position fails. */
        if (unread && !repair) {
            result->read_errors++;
        } else if (mismatch | unread) {
            /* A position waiting in the journal is not a mismatch: its
             * parity is about to be recomputed, and it is the journal's to
             * write.  Taking write_lock first lets any write that has
             * reached the disk but not yet the bitmap finish marking. */
            if (s->journal) {
                pthread_rwlock_wrlock(&s->write_lock);
                pthread_rwlock_unlock(&s->write_lock);
                if (journal_position_stale(s->journal, pos)) {
                    pthread_rwlock_unlock(&s->parity_lock);
                    result->positions_pending++;
                    continue;
                }
            }
            result->parity_mismatches++;
            report_mismatch(s, pos, mismatch | unread, repair, &listed);
            if (repair) {
                int write_err = 0;
                for (unsigned p = 0; p < np; p++) {
                    if (!((mismatch | unread) & (1u << p)))
                        continue;
                    if (unread & (1u << p))
                        fprintf(stderr, "repair: parity level %u could not be "
                                "read at position %u; rewriting it\n",
                                p + 1, pos);
                    if (parity_write_block(s->parity, p, pos, v[nd + p]) != 0)
                        write_err = 1;
                }
                if (!write_err)
                    result->parity_fixed++;
                else
                    result->read_errors++;
            }
        }
        pthread_rwlock_unlock(&s->parity_lock);
    }

    /* What was fixed is fixed once it is on the disk. */
    if (repair && result->parity_fixed > 0) {
        uint32_t sf = parity_sync(s->parity);
        if (sf) {
            fprintf(stderr, "repair: ERROR: syncing the repaired parity "
                            "failed (%s); run the repair again\n",
                    strerror(parity_errno(s->parity, __builtin_ctz(sf))));
            result->read_errors++;
        }
    }

    __atomic_store_n(&s->scrub_end, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s->scrub_pos, 0, __ATOMIC_RELAXED);
    free(freeptr);
    return stopped;
}
