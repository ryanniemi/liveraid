#include "journal.h"
#include "state.h"
#include "parity.h"
#include "metadata.h"
#include "intent.h"
#include "drive.h"
#include "sums.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

/* Seconds between attempts to update positions whose parity is stale, at
 * first.  Each attempt that gets none of them done doubles the wait, up to
 * LR_STALE_RETRY_MAX_S: when a parity write is what fails, an attempt reads
 * a block from every drive for every one of them. */
#define LR_STALE_RETRY_S     60
#define LR_STALE_RETRY_MAX_S 3600

/* Positions of a resync pass handled per worker cycle.  Small, so that a
 * flush or a drain never waits long behind it. */
#define LR_RESYNC_CHUNK 32

/* A level with more stale positions than this is taken out of use as a
 * whole rather than retried position by position. */
#define LR_LEVEL_FAIL_MAX 1024

/* ------------------------------------------------------------------ */
/* Bitmap helpers                                                       */
/* ------------------------------------------------------------------ */

/* Grow *bm to hold at least `words` words.  Returns 0, or -1 if out of
 * memory (the bitmap is then unchanged). */
static int bm_reserve(uint64_t **bm, uint32_t *bm_words, uint32_t words)
{
    if (words <= *bm_words)
        return 0;
    uint64_t *p = realloc(*bm, (size_t)words * sizeof(uint64_t));
    if (!p)
        return -1;
    memset(p + *bm_words, 0, (size_t)(words - *bm_words) * sizeof(uint64_t));
    *bm       = p;
    *bm_words = words;
    return 0;
}

/* Set a bit.  Returns 1 if it was clear, 0 if it was set already, -1 if
 * the bitmap could not be grown to hold it. */
static int bm_set(uint64_t **bm, uint32_t *bm_words, uint32_t pos)
{
    uint32_t word = pos / 64;
    if (word >= *bm_words && bm_reserve(bm, bm_words, (word + 1) * 2) != 0 &&
        bm_reserve(bm, bm_words, word + 1) != 0)
        return -1;
    uint64_t bit = (uint64_t)1 << (pos % 64);
    if ((*bm)[word] & bit)
        return 0;
    (*bm)[word] |= bit;
    return 1;
}

/* A copy of the set bits, trimmed. */
static uint64_t *bm_dup(const uint64_t *bm, uint32_t words)
{
    uint64_t *c = malloc((size_t)(words ? words : 1) * sizeof(uint64_t));
    if (c && words)
        memcpy(c, bm, (size_t)words * sizeof(uint64_t));
    return c;
}

static int bm_test(const uint64_t *bm, uint32_t bm_words, uint32_t pos)
{
    uint32_t word = pos / 64;
    if (!bm || word >= bm_words)
        return 0;
    /* The in-flight batch has bits cleared by drain threads as they go. */
    return (__atomic_load_n(&bm[word], __ATOMIC_RELAXED) >> (pos % 64)) & 1;
}

static int bm_is_empty(const uint64_t *bm, uint32_t bm_words)
{
    for (uint32_t w = 0; bm && w < bm_words; w++)
        if (bm[w]) return 0;
    return 1;
}

static uint32_t bm_count(const uint64_t *bm, uint32_t bm_words)
{
    uint32_t n = 0;
    for (uint32_t w = 0; bm && w < bm_words; w++)
        n += (uint32_t)__builtin_popcountll(bm[w]);
    return n;
}

/* dst |= src.  Returns 0, or -1 if dst could not be grown. */
static int bm_merge(uint64_t **dst, uint32_t *dst_words,
                    const uint64_t *src, uint32_t src_words)
{
    while (src_words > 0 && src[src_words - 1] == 0)
        src_words--;
    if (bm_reserve(dst, dst_words, src_words) != 0)
        return -1;
    for (uint32_t w = 0; w < src_words; w++)
        (*dst)[w] |= src[w];
    return 0;
}

/* ------------------------------------------------------------------ */
/* Touched sets: which drives' blocks changed since their checksums     */
/* ------------------------------------------------------------------ */

#define TOUCH_WORDS (LR_TOUCH_LEAF / 64)

/* Set pos in t.  Returns 1 if it was clear, 0 if set already, -1 if out of
 * memory.  Caller holds bitmap_lock. */
static int touch_set_bit(struct touch_set *t, uint32_t pos)
{
    uint32_t li = pos / LR_TOUCH_LEAF, bit = pos % LR_TOUCH_LEAF;
    if (li >= t->nleaf) {
        uint32_t n = li + 1 > t->nleaf * 2 ? li + 1 : t->nleaf * 2;
        uint64_t **nl = realloc(t->leaf, n * sizeof(*nl));
        if (!nl)
            return -1;
        t->leaf = nl;
        uint32_t *nc = realloc(t->count, n * sizeof(*nc));
        if (!nc)
            return -1;
        t->count = nc;
        for (uint32_t i = t->nleaf; i < n; i++) {
            t->leaf[i]  = NULL;
            t->count[i] = 0;
        }
        t->nleaf = n;
    }
    if (!t->leaf[li] && !(t->leaf[li] = calloc(TOUCH_WORDS, sizeof(uint64_t))))
        return -1;
    uint64_t m = 1ull << (bit % 64);
    if (t->leaf[li][bit / 64] & m)
        return 0;
    t->leaf[li][bit / 64] |= m;
    t->count[li]++;
    return 1;
}

/* Test pos in t, and clear it if `clear`; a leaf left empty is freed. */
static int touch_test(struct touch_set *t, uint32_t pos, int clear)
{
    uint32_t li = pos / LR_TOUCH_LEAF, bit = pos % LR_TOUCH_LEAF;
    if (li >= t->nleaf || !t->leaf[li])
        return 0;
    uint64_t m = 1ull << (bit % 64);
    if (!(t->leaf[li][bit / 64] & m))
        return 0;
    if (clear) {
        t->leaf[li][bit / 64] &= ~m;
        if (--t->count[li] == 0) {
            free(t->leaf[li]);
            t->leaf[li] = NULL;
        }
    }
    return 1;
}

static void touch_free(struct touch_set *t)
{
    for (uint32_t i = 0; i < t->nleaf; i++)
        free(t->leaf[i]);
    free(t->leaf);
    free(t->count);
    memset(t, 0, sizeof(*t));
}

/*
 * A drive's block changed and that could not be recorded: nothing can tell
 * a block that changed then from one that went bad, so until a full repair
 * a block that does not match its checksum is taken as changed (sums.h).
 * Caller holds bitmap_lock.
 */
static void touch_lost(lr_journal *j)
{
    if (!j->touch_lost)
        fprintf(stderr, "journal: ERROR: out of memory recording which "
                        "blocks changed.  Until a repair (SIGUSR2) has "
                        "checked every position, a block that does not "
                        "match its checksum is taken as changed, not as "
                        "damaged.\n");
    j->touch_lost = 1;
    __atomic_store_n(&j->state->sums_suspect, 1, __ATOMIC_RELAXED);
    j->levels_changed = 1;      /* have the worker save the content file */
}

/* Set pos in the drive's touched set (every drive's for LR_ALL_DRIVES).
 * Returns 1 if that is news, 0 if not.  Caller holds bitmap_lock. */
static int touch_mark(lr_journal *j, unsigned drive, uint32_t pos)
{
    int r = drive < LR_DRIVE_MAX ? touch_set_bit(&j->touch[drive], pos)
                                 : bm_set(&j->touch_all, &j->touch_all_words, pos);
    if (r < 0 && drive < LR_DRIVE_MAX)
        r = bm_set(&j->touch_all, &j->touch_all_words, pos);
    if (r < 0) {
        touch_lost(j);
        return 1;
    }
    return r;
}

static void touched(lr_journal *j, uint32_t pos, lr_dmask *m, int clear)
{
    lr_state *s = j->state;
    memset(m, 0, sizeof(*m));
    pthread_mutex_lock(&j->bitmap_lock);
    int all = bm_test(j->touch_all, j->touch_all_words, pos);
    if (all && clear)
        j->touch_all[pos / 64] &= ~(1ull << (pos % 64));
    for (unsigned d = 0; d < s->drive_count; d++)
        if (touch_test(&j->touch[d], pos, clear) || all)
            dm_set(m, d);
    pthread_mutex_unlock(&j->bitmap_lock);
}

void journal_take_touched(lr_journal *j, uint32_t pos, lr_dmask *mask)
{
    touched(j, pos, mask, 1);
}

void journal_peek_touched(lr_journal *j, uint32_t pos, lr_dmask *mask)
{
    touched(j, pos, mask, 0);
}

void journal_put_touched(lr_journal *j, uint32_t pos, const lr_dmask *mask)
{
    lr_state *s = j->state;
    pthread_mutex_lock(&j->bitmap_lock);
    for (unsigned d = 0; d < s->drive_count; d++)
        if (dm_test(mask, d))
            touch_mark(j, d, pos);
    pthread_mutex_unlock(&j->bitmap_lock);
}

void journal_add_suspect(lr_journal *j, uint32_t pos)
{
    pthread_mutex_lock(&j->bitmap_lock);
    for (uint32_t i = 0; i < j->nsuspects; i++)
        if (j->suspects[i] == pos) {
            pthread_mutex_unlock(&j->bitmap_lock);
            return;
        }
    if (j->nsuspects == j->suspects_cap) {
        uint32_t n = j->suspects_cap ? j->suspects_cap * 2 : 16;
        uint32_t *ns = realloc(j->suspects, n * sizeof(*ns));
        if (!ns) {
            /* Not looked at again: the position stays stale and the drain
             * finds the same block at its next try. */
            pthread_mutex_unlock(&j->bitmap_lock);
            return;
        }
        j->suspects     = ns;
        j->suspects_cap = n;
    }
    j->suspects[j->nsuspects++] = pos;
    pthread_mutex_unlock(&j->bitmap_lock);
}

/*
 * A position whose parity may be wrong could not be recorded: out of memory
 * growing a bitmap.  Nothing says where it is, so no parity can be trusted:
 * every level is taken out of use at once, and the worker writes them all
 * in full (see resync_step).  Caller holds bitmap_lock.
 */
static void journal_lost(lr_journal *j)
{
    __atomic_store_n(&j->state->parity_valid, 0, __ATOMIC_RELAXED);
    j->lost           = 1;
    j->levels_changed = 1;
    j->wake_pending   = 1;
}

/* ------------------------------------------------------------------ */
/* Persistent bitmap (crash journal)                                   */
/* ------------------------------------------------------------------ */

/*
 * On-disk format (little-endian):
 *   magic[4]         "LRBM"
 *   bitmap_words[4]  uint32_t
 *   array_id[32]     the array's ID as in the content file (zeros if none),
 *                    so a file another array left here is not taken for
 *                    this one's: an empty one would say nothing is stale
 *   bitmap data      uint64_t[bitmap_words]
 *   crc32[4]         uint32_t, of everything before it
 */
#define BM_ID    32
#define BM_HDR   (8 + BM_ID)
#define BM_TRAIL 4

static void bitmap_id(const lr_journal *j, uint8_t out[BM_ID])
{
    memset(out, 0, BM_ID);
    if (j->state)
        memcpy(out, j->state->array_id, strnlen(j->state->array_id, BM_ID));
}

/* Write one copy.  Returns 0 or an errno. */
static int write_bitmap_copy(const lr_journal *j, const char *path,
                             const uint64_t *bm, uint32_t words)
{
    char tmp[PATH_MAX + 16];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return errno;

    const uint8_t magic[4] = { 'L', 'R', 'B', 'M' };
    size_t  bytes = (size_t)words * sizeof(uint64_t);
    int     werr  = 0;
    uint8_t hdr[BM_HDR];
    memcpy(hdr, magic, 4);
    memcpy(hdr + 4, &words, 4);
    bitmap_id(j, hdr + 8);
    uint32_t crc = metadata_crc32_update(0, hdr, BM_HDR);
    crc = metadata_crc32_update(crc, bm, bytes);
    if (write(fd, hdr, BM_HDR) != BM_HDR)
        werr = errno ? errno : EIO;
    for (size_t done = 0; !werr && done < bytes; ) {
        ssize_t n = write(fd, (const char *)bm + done, bytes - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            werr = errno;
        } else {
            done += (size_t)n;
        }
    }
    if (!werr && write(fd, &crc, BM_TRAIL) != BM_TRAIL)
        werr = errno ? errno : EIO;
    if (!werr && fsync(fd) != 0)
        werr = errno;
    if (close(fd) != 0 && !werr)
        werr = errno;
    if (!werr && rename(tmp, path) != 0)
        werr = errno;
    if (werr) {
        unlink(tmp);
        return werr;
    }

    /* Make the rename itself durable. */
    char dir[PATH_MAX + 16];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        if (slash == dir)
            slash[1] = '\0';
        else
            *slash = '\0';
        int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            fsync(dfd);
            close(dfd);
        }
    }
    return 0;
}

/*
 * Copy every position whose parity is not known to be current on disk:
 * those waiting to be drained, the batch being drained (all of it, until
 * its parity has been synced), and those the drain could not update.
 * Caller holds bitmap_lock.  Returns 0, or -1 if out of memory.
 */
static int bitmap_snapshot(lr_journal *j, uint64_t **out, uint32_t *out_words)
{
    uint64_t *copy  = NULL;
    uint32_t  words = 0;
    int ok = bm_merge(&copy, &words, j->bitmap,   j->bitmap_words)   == 0 &&
             bm_merge(&copy, &words, j->unsynced, j->unsynced_words) == 0 &&
             bm_merge(&copy, &words, j->stale,    j->stale_words)    == 0;
    if (!ok) {
        free(copy);
        fprintf(stderr, "journal: out of memory saving the bitmap file\n");
        return -1;
    }
    while (words > 0 && copy[words - 1] == 0)
        words--;
    *out       = copy;
    *out_words = words;
    return 0;
}

/* Write the copies.  Caller holds save_lock.  Returns 0 when at least one
 * copy was written (each failure is reported), -1 when none was. */
static int bitmap_write_files(lr_journal *j, const uint64_t *copy, uint32_t words)
{
    /* Written even when empty: an empty file says "nothing is out of date",
     * where no file at all would leave that unknown. */
    unsigned written = 0;
    for (unsigned i = 0; i < j->bitmap_npaths; i++) {
        int err = write_bitmap_copy(j, j->bitmap_paths[i], copy, words);
        if (err)
            fprintf(stderr, "journal: cannot save the bitmap file '%s': %s\n",
                    j->bitmap_paths[i], strerror(err));
        else
            written++;
    }
    return written > 0 || j->bitmap_npaths == 0 ? 0 : -1;
}

static int journal_bitmap_save(lr_journal *j)
{
    if (j->bitmap_npaths == 0)
        return 0;

    pthread_mutex_lock(&j->save_lock);
    uint64_t *copy  = NULL;
    uint32_t  words = 0;
    pthread_mutex_lock(&j->bitmap_lock);
    int rc = bitmap_snapshot(j, &copy, &words);
    pthread_mutex_unlock(&j->bitmap_lock);
    /* Out of memory: keep whatever files are there rather than lose them. */
    if (rc == 0)
        rc = bitmap_write_files(j, copy, words);
    free(copy);
    pthread_mutex_unlock(&j->save_lock);
    return rc;
}

int journal_save_bitmap(lr_journal *j)
{
    return journal_bitmap_save(j);
}

int journal_checkpoint(lr_state *s)
{
    lr_journal *j = s->journal;

    metadata_save_lock();
    if (j)
        pthread_mutex_lock(&j->save_lock);

    /* The snapshot: the content file image, the dirty positions, and the
     * marker in the intent log, with no change to the namespace (state_lock)
     * or to the dirty set (bitmap_lock) in between. */
    char     *img   = NULL;
    size_t    len   = 0;
    uint64_t *copy  = NULL;
    uint32_t  words = 0;
    off_t     mark  = -1;

    pthread_rwlock_rdlock(&s->state_lock);
    int rc = metadata_build(s, &img, &len);
    uint64_t gen = s->generation;
    if (rc == 0) {
        if (j) {
            pthread_mutex_lock(&j->bitmap_lock);
            rc = bitmap_snapshot(j, &copy, &words);
            if (rc == 0)
                mark = intent_mark(s);
            pthread_mutex_unlock(&j->bitmap_lock);
        } else {
            mark = intent_mark(s);
        }
    }
    pthread_rwlock_unlock(&s->state_lock);

    /* Then the disk writes, with nothing held that a write to the mount
     * needs.  The bitmap first: a log record may only be dropped once the
     * positions it named are in a saved bitmap and its change is in a saved
     * content file. */
    if (rc == 0 && j && bitmap_write_files(j, copy, words) != 0)
        rc = -1;
    if (rc == 0) {
        rc = metadata_write(s, img, len);
        if (rc >= 0)
            intent_compact(s, mark, gen);
    }

    free(img);
    free(copy);
    if (j)
        pthread_mutex_unlock(&j->save_lock);
    metadata_save_unlock();
    return rc;
}

/* Load one copy and merge it.  Returns 0 if loaded, 1 if there is no
 * file, -1 if it is there but cannot be used. */
static int load_bitmap_copy(lr_journal *j, const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT)
            return 1;
        fprintf(stderr, "journal: cannot read bitmap file '%s': %s\n",
                path, strerror(errno));
        return -1;
    }

    /* Positions are 32 bits wide, so the largest bitmap is 2^26 words.  The
     * word count must also agree with the size of the file. */
    uint8_t     hdr[BM_HDR], id[BM_ID];
    uint32_t    words = 0, crc = 0;
    struct stat st;
    const char *why = NULL;
    uint64_t   *bm  = NULL;

    if (fstat(fd, &st) != 0 || read(fd, hdr, BM_HDR) != BM_HDR)
        why = "too short";
    else if (memcmp(hdr, "LRBM", 4) != 0)
        why = "bad magic";
    else if (bitmap_id(j, id), memcmp(hdr + 8, id, BM_ID) != 0)
        why = "written by another array";
    else if (memcpy(&words, hdr + 4, 4), words > 0x4000000u ||
             (uint64_t)st.st_size !=
                 BM_HDR + (uint64_t)words * sizeof(uint64_t) + BM_TRAIL)
        why = "size does not match its header";
    else if (words > 0 && !(bm = calloc(words, sizeof(uint64_t))))
        why = "out of memory";
    else {
        size_t bytes = (size_t)words * sizeof(uint64_t);
        for (size_t done = 0; done < bytes; ) {
            ssize_t n = read(fd, (char *)bm + done, bytes - done);
            if (n > 0)
                done += (size_t)n;
            else if (n < 0 && errno == EINTR)
                continue;
            else {
                why = "read error";
                break;
            }
        }
        if (!why && read(fd, &crc, BM_TRAIL) != BM_TRAIL)
            why = "read error";
        if (!why) {
            uint32_t want = metadata_crc32_update(0, hdr, BM_HDR);
            want = metadata_crc32_update(want, bm, bytes);
            if (want != crc)
                why = "checksum mismatch";
        }
    }
    close(fd);

    if (!why && words > 0) {
        /* Which drive changed is not saved: any may have. */
        pthread_mutex_lock(&j->bitmap_lock);
        if (bm_merge(&j->bitmap, &j->bitmap_words, bm, words) != 0 ||
            bm_merge(&j->touch_all, &j->touch_all_words, bm, words) != 0)
            why = "out of memory";
        pthread_mutex_unlock(&j->bitmap_lock);
    }
    free(bm);

    if (why) {
        fprintf(stderr, "journal: bitmap file '%s' cannot be used (%s)\n",
                path, why);
        return -1;
    }
    return 0;
}

static int journal_bitmap_load(lr_journal *j)
{
    int loaded = 0, bad = 0;
    for (unsigned i = 0; i < j->bitmap_npaths; i++) {
        int r = load_bitmap_copy(j, j->bitmap_paths[i]);
        if (r == 0)
            loaded++;
        else if (r < 0)
            bad++;
    }
    if (bad)
        return -1;
    if (!loaded)
        return 1;
    pthread_mutex_lock(&j->bitmap_lock);
    int any = !bm_is_empty(j->bitmap, j->bitmap_words);
    pthread_mutex_unlock(&j->bitmap_lock);
    if (any)
        fprintf(stderr, "journal: restored the positions with out-of-date "
                        "parity from the bitmap file\n");
    return 0;
}

static void bm_clip(uint64_t *bm, uint32_t words, uint32_t limit)
{
    for (uint64_t pos = limit; pos < (uint64_t)words * 64; ) {
        uint32_t w = (uint32_t)(pos / 64);
        if (pos % 64 == 0) {
            bm[w] = 0;
            pos += 64;
        } else {
            bm[w] &= ~(1ull << (pos % 64));
            pos++;
        }
    }
}

void journal_clip(lr_journal *j, uint32_t limit)
{
    pthread_mutex_lock(&j->bitmap_lock);
    bm_clip(j->bitmap, j->bitmap_words, limit);
    bm_clip(j->touch_all, j->touch_all_words, limit);
    pthread_mutex_unlock(&j->bitmap_lock);
}

/* ------------------------------------------------------------------ */
/* Parallel parity drain                                               */
/* ------------------------------------------------------------------ */

/* "1, 3" for a level mask (levels are numbered from 1 for the user). */
static const char *level_list(uint32_t mask, char *buf, size_t sz)
{
    size_t n = 0;
    buf[0] = '\0';
    for (unsigned p = 0; p < LR_LEV_MAX; p++) {
        if (!(mask & (1u << p)))
            continue;
        int w = snprintf(buf + n, sz - n, "%s%u", n ? ", " : "", p + 1);
        if (w < 0 || (size_t)w >= sz - n)
            break;
        n += (size_t)w;
    }
    return buf;
}

/*
 * Recompute parity for one position of the batch being drained and, if that
 * worked, clear its bit in the batch.  Bits still set when the drain is over
 * are the positions whose parity could not be brought up to date: on every
 * level if the data could not be read, or on the levels recorded in
 * lvl_stale if only their writes failed.
 */
static void drain_position(lr_journal *j, uint64_t *batch, uint32_t pos, void **v)
{
    lr_state *s = j->state;
    uint32_t  failed = 0;

    pthread_rwlock_rdlock(&s->parity_lock);
    int rc = parity_update_position(s, pos, v, &failed);    /* takes state_lock */
    pthread_rwlock_unlock(&s->parity_lock);

    /* A block that had not changed does not match its checksum: the
     * position stays stale, and the worker looks at it again once the
     * batch is done. */
    if (rc == LR_UPDATE_SUSPECT)
        journal_add_suspect(j, pos);
    if (rc != 0)
        return;

    /* A failed write to a level that is not in use only matters to a resync
     * pass that thinks it has that position behind it. */
    uint32_t valid = __atomic_load_n(&s->parity_valid, __ATOMIC_RELAXED);
    if (failed & ~valid)
        __atomic_fetch_or(&j->resync_spoiled, failed & ~valid, __ATOMIC_RELAXED);
    failed &= valid;

    if (failed == 0) {
        __atomic_fetch_and(&batch[pos / 64], ~((uint64_t)1 << (pos % 64)),
                           __ATOMIC_RELAXED);
        return;
    }

    /* Leave the batch bit set and say which levels it is about. */
    pthread_mutex_lock(&j->bitmap_lock);
    for (unsigned p = 0; p < LR_LEV_MAX; p++)
        if ((failed & (1u << p)) &&
            bm_set(&j->lvl_stale[p], &j->lvl_words[p], pos) < 0)
            journal_lost(j);
    pthread_mutex_unlock(&j->bitmap_lock);
}


/* Seconds on the monotonic clock: the worker's intervals and retry times
 * must not stretch when the wall clock is set back. */
static time_t mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/* A condition variable whose timed waits use the monotonic clock. */
static int cond_init_mono(pthread_cond_t *c)
{
    pthread_condattr_t a;
    if (pthread_condattr_init(&a) != 0)
        return -1;
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    int r = pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
    return r;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/*
 * What the worker must keep doing however long a drain takes: the
 * checkpoint every save_interval_s, and the sync of the intent log every
 * interval_ms.  Called by the worker thread, at the top of each cycle and
 * between the positions it drains; never by other drain threads.
 */
static void worker_duties(lr_journal *j)
{
    uint64_t now = now_ms();
    if (j->save_interval_s > 0 &&
        now - j->last_save_ms >= (uint64_t)j->save_interval_s * 1000) {
        j->last_save_ms = now;
        journal_checkpoint(j->state);
    }
    if (now - j->last_sync_ms >= j->interval_ms) {
        j->last_sync_ms = now;
        intent_sync(j->state);
    }
}

/* Counts the drain threads still running, for the worker to wait on. */
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    unsigned        left;
} drain_wait_t;

typedef struct {
    lr_journal   *journal;
    uint64_t     *batch;
    uint32_t     *positions;
    uint32_t      count;
    void        **v;
    int           duties;   /* run on the worker thread: keep up its duties */
    drain_wait_t *wait;     /* run on a thread of its own: say when done */
} parity_work_t;

static void *parity_worker_thread(void *arg)
{
    parity_work_t *w = (parity_work_t *)arg;
    for (uint32_t i = 0; i < w->count; i++) {
        drain_position(w->journal, w->batch, w->positions[i], w->v);
        if (w->duties)
            worker_duties(w->journal);
    }
    if (w->wait) {
        pthread_mutex_lock(&w->wait->lock);
        w->wait->left--;
        pthread_cond_signal(&w->wait->cond);
        pthread_mutex_unlock(&w->wait->lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Parity levels going out of use, and coming back                     */
/* ------------------------------------------------------------------ */

/* Ask the worker to save the content file: s->parity_valid changed. */
static void levels_changed(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);
    j->levels_changed = 1;
    j->wake_pending   = 1;
    pthread_mutex_unlock(&j->bitmap_lock);
}

void journal_request_checkpoint(lr_journal *j)
{
    levels_changed(j);
}

/*
 * Too many positions are stale on one level: its disk is full or failing.
 * Stop tracking them one by one and take the whole level out of use.  It is
 * rewritten in full at a later mount.  Called after a drain, with
 * bitmap_lock held; returns the levels taken out.
 */
static uint32_t park_failing_levels(lr_journal *j)
{
    lr_state *s = j->state;
    uint32_t  out = 0;

    for (unsigned p = 0; p < LR_LEV_MAX; p++) {
        if (bm_count(j->lvl_stale[p], j->lvl_words[p]) <= LR_LEVEL_FAIL_MAX)
            continue;

        /* Positions stale on this level alone are current again as far as
         * the levels still in use go. */
        for (uint32_t w = 0; w < j->lvl_words[p] && w < j->stale_words; w++) {
            uint64_t others = 0;
            for (unsigned q = 0; q < LR_LEV_MAX; q++)
                if (q != p && w < j->lvl_words[q])
                    others |= j->lvl_stale[q][w];
            j->stale[w] &= ~(j->lvl_stale[p][w] & ~others);
        }
        free(j->lvl_stale[p]);
        j->lvl_stale[p] = NULL;
        j->lvl_words[p] = 0;

        __atomic_fetch_and(&s->parity_valid, ~(1u << p), __ATOMIC_RELAXED);
        j->parked        |= 1u << p;
        j->levels_changed = 1;
        out              |= 1u << p;
    }
    return out;
}

/*
 * Resync: write whole parity levels.
 *
 * A level that is open but not valid (new, back after being unavailable,
 * replaced by an empty file, or all of them after the drive order changed)
 * holds nothing that can be trusted.  The worker rewrites it from position 0
 * to the highest position in use, a few positions per cycle, and marks it
 * valid when a pass gets to the end without a failed write.  Until then
 * recovery does not use it.  Positions written by ordinary drains meanwhile
 * go to every open level, so they need no second visit.
 *
 * A pass cannot finish while data is unreadable (a drive is missing): the
 * parity for those positions cannot be computed.  It is abandoned and tried
 * again later.
 *
 * Sets *more when the pass has work left, so the worker comes straight back.
 */
static void resync_step(lr_journal *j, void **v, int *more)
{
    lr_state *s = j->state;
    char      buf[64];

    if (!v || !s->parity)
        return;

    uint32_t spoiled = __atomic_exchange_n(&j->resync_spoiled, 0, __ATOMIC_RELAXED);
    if (j->resync_levels & spoiled) {
        j->resync_levels &= ~spoiled;
        j->parked        |= spoiled;
        if (!(j->resync_reported & spoiled))
            fprintf(stderr, "journal: write to parity level(s) %s failed; "
                            "not initialised, will be tried again at the "
                            "next mount\n",
                    level_list(spoiled, buf, sizeof(buf)));
        j->resync_reported |= spoiled;
    }

    if (!j->resync_levels) {
        uint32_t valid = __atomic_load_n(&s->parity_valid, __ATOMIC_RELAXED);
        uint32_t need  = parity_open_mask(s->parity) & ~valid & ~j->parked;
        if (!need || mono_s() < j->resync_next_try)
            return;

        pthread_rwlock_rdlock(&s->state_lock);
        uint32_t end = 0;
        for (unsigned d = 0; d < s->drive_count; d++)
            if (s->drives[d].pos_alloc.next_free > end)
                end = s->drives[d].pos_alloc.next_free;
        pthread_rwlock_unlock(&s->state_lock);

        j->resync_levels = need;
        j->resync_pos    = 0;
        j->resync_end    = end;
        if (end > 0)
            fprintf(stderr, "journal: writing parity level(s) %s in full "
                            "(%u positions)\n",
                    level_list(need, buf, sizeof(buf)), end);
    }

    for (unsigned n = 0; n < LR_RESYNC_CHUNK && j->resync_pos < j->resync_end; n++) {
        uint32_t failed = 0;

        pthread_rwlock_rdlock(&s->parity_lock);
        int rc = parity_update_position(s, j->resync_pos, v, &failed);
        pthread_rwlock_unlock(&s->parity_lock);

        /* A block that had not changed does not match its checksum: look
         * at it now, then do the position again (next time round). */
        if (rc == LR_UPDATE_SUSPECT &&
            parity_fix_position(s, j->resync_pos) != LR_FIX_RETRY)
            continue;
        if (rc != 0) {
            if (!j->resync_data_reported)
                fprintf(stderr, "journal: parity level(s) %s cannot be "
                                "written in full while data is unreadable "
                                "(position %u); will try again\n",
                        level_list(j->resync_levels, buf, sizeof(buf)),
                        j->resync_pos);
            j->resync_data_reported = 1;
            j->resync_levels   = 0;
            j->resync_next_try = mono_s() + LR_STALE_RETRY_S;
            return;
        }
        if (failed & j->resync_levels) {
            uint32_t lost = failed & j->resync_levels;
            fprintf(stderr, "journal: write to parity level(s) %s failed at "
                            "position %u (%s); not initialised, will be tried "
                            "again at the next mount\n",
                    level_list(lost, buf, sizeof(buf)), j->resync_pos,
                    strerror(parity_errno(s->parity, __builtin_ctz(lost))));
            j->resync_levels &= ~lost;
            j->parked        |= lost;
            if (!j->resync_levels)
                return;
        }
        /* A level in use that fails here is left to the drain to notice:
         * this position's parity on it was either right already or is
         * waiting in the bitmap. */
        j->resync_pos++;
    }

    if (j->resync_pos < j->resync_end) {
        *more = 1;
        return;
    }

    /* A level is only in use once what was written to it is on the disk. */
    uint32_t done = j->resync_levels;
    uint32_t sf   = parity_sync(s->parity) & done;
    if (s->sums)
        sums_sync(s);
    if (sf) {
        fprintf(stderr, "journal: syncing parity level(s) %s failed (%s); "
                        "not initialised, will be tried again at the next "
                        "mount\n",
                level_list(sf, buf, sizeof(buf)),
                strerror(parity_errno(s->parity, __builtin_ctz(sf))));
        j->parked |= sf;
        done      &= ~sf;
        j->resync_levels = 0;
        if (!done)
            return;
    }
    __atomic_fetch_or(&s->parity_valid, done, __ATOMIC_RELAXED);
    j->resync_levels        = 0;
    j->resync_data_reported = 0;
    if (j->resync_end > 0)
        fprintf(stderr, "journal: parity level(s) %s written in full and in "
                        "use\n", level_list(done, buf, sizeof(buf)));
    levels_changed(j);
}

/* ------------------------------------------------------------------ */
/* Scrub requested by signal                                           */
/* ------------------------------------------------------------------ */

/*
 * Runs on its own thread: a scrub takes as long as reading the whole array,
 * and the worker has parity to drain and saves to make meanwhile.
 */
static void *scrub_thread_fn(void *arg)
{
    lr_journal *j = (lr_journal *)arg;
    int repair = j->scrub_thread_repair;

    lr_scrub_result result;
    int rc = parity_scrub(j->state, &result, repair, &j->scrub_stop);

    const char *what = repair ? "repair" : "scrub";
    char damage[96] = "";
    if (rc >= 0 && result.blocks_damaged) {
        if (repair)
            snprintf(damage, sizeof(damage),
                     ", %u block(s) not matching their checksums "
                     "(%u restored)",
                     result.blocks_damaged, result.blocks_restored);
        else
            snprintf(damage, sizeof(damage),
                     ", %u block(s) not matching their checksums",
                     result.blocks_damaged);
    }
    if (rc < 0)
        fprintf(stderr, "%s: out of memory, nothing checked\n", what);
    else if (repair)
        fprintf(stderr,
                "repair: %u positions checked, "
                "%u mismatches, %u fixed, %u read errors%s%s\n",
                result.positions_checked,
                result.parity_mismatches,
                result.parity_fixed,
                result.read_errors, damage,
                rc > 0 ? " (stopped early)" : "");
    else
        fprintf(stderr,
                "scrub: %u positions checked, "
                "%u parity mismatches, %u read errors%s%s\n",
                result.positions_checked,
                result.parity_mismatches,
                result.read_errors, damage,
                rc > 0 ? " (stopped early)" : "");

    journal_scrub_end(j);
    return NULL;
}

static void start_signal_scrub(lr_journal *j, int repair)
{
    if (journal_scrub_begin(j) != 0) {
        fprintf(stderr, "%s: a scrub is already running; request ignored\n",
                repair ? "repair" : "scrub");
        return;
    }
    /* The slot was free, so an earlier thread has finished: reap it.
     * (scrub_thread_started is the worker's; atomic so tests can watch.) */
    if (__atomic_load_n(&j->scrub_thread_started, __ATOMIC_ACQUIRE)) {
        pthread_join(j->scrub_thread, NULL);
        __atomic_store_n(&j->scrub_thread_started, 0, __ATOMIC_RELEASE);
    }
    j->scrub_thread_repair = repair;
    if (lr_thread_create(&j->scrub_thread, scrub_thread_fn, j) != 0) {
        fprintf(stderr, "%s: could not start a thread; nothing checked\n",
                repair ? "repair" : "scrub");
        journal_scrub_end(j);
        return;
    }
    __atomic_store_n(&j->scrub_thread_started, 1, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------------ */
/* Background worker                                                    */
/* ------------------------------------------------------------------ */

static int bitmap_is_empty(lr_journal *j)
{
    return bm_is_empty(j->bitmap, j->bitmap_words);
}

void journal_chunk(uint32_t total, unsigned parts, unsigned t,
                   uint32_t *start, uint32_t *count)
{
    uint32_t base  = total / parts;
    uint32_t extra = total % parts;   /* the first `extra` parts get one more */

    *start = t * base + (t < extra ? t : extra);
    *count = base + (t < extra ? 1 : 0);
}

/*
 * The levels whose fdatasync failed after a drain: what was written to them
 * may not be on the disk, so every position of the batch is stale on them
 * (a position stale on every level already stays so).  Caller holds
 * bitmap_lock; `batch` is what is still set of the batch, `all` the whole
 * batch.
 */
static void sync_failed_stale(lr_journal *j, uint64_t *batch, const uint64_t *all,
                              uint32_t words, uint32_t levels)
{
    for (uint32_t w = 0; w < words; w++) {
        if (!all[w])
            continue;
        uint64_t anylvl = 0;
        for (unsigned q = 0; q < LR_LEV_MAX; q++)
            if (w < j->lvl_words[q])
                anylvl |= j->lvl_stale[q][w];
        uint64_t every = batch[w] & ~anylvl;   /* stale on every level */
        uint64_t add   = all[w] & ~every;
        for (unsigned p = 0; p < LR_LEV_MAX && add; p++) {
            if (!(levels & (1u << p)))
                continue;
            if (bm_reserve(&j->lvl_stale[p], &j->lvl_words[p], w + 1) != 0) {
                journal_lost(j);
                continue;
            }
            j->lvl_stale[p][w] |= add;
        }
        batch[w] |= all[w];
    }
}

/* Drain one batch: positions[] (or, without memory for it, the bitmap
 * itself), split across the drain threads. */
static void drain_batch(lr_journal *j, uint64_t *old_bm, uint32_t old_words,
                        void **v)
{
    lr_state *s  = j->state;
    unsigned  nd = s->drive_count;
    unsigned  np = s->parity->levels;
    unsigned  nt = j->nthreads > 0 ? j->nthreads : 1;

    /* Collect the positions */
    uint32_t  pos_count = bm_count(old_bm, old_words);
    uint32_t *positions = malloc((size_t)(pos_count ? pos_count : 1) * sizeof(uint32_t));
    if (!positions) {
        /* No memory for the position list: walk the bitmap */
        for (uint32_t w = 0; w < old_words; w++) {
            uint64_t word = old_bm[w];
            while (word) {
                int bit = __builtin_ctzll(word);
                word &= word - 1;
                drain_position(j, old_bm, w * 64 + (uint32_t)bit, v);
                worker_duties(j);
            }
        }
        return;
    }
    uint32_t idx = 0;
    for (uint32_t w = 0; w < old_words; w++) {
        uint64_t word = old_bm[w];
        while (word) {
            int bit = __builtin_ctzll(word);
            positions[idx++] = w * 64 + (uint32_t)bit;
            word &= word - 1;
        }
    }

    if (nt > pos_count)
        nt = pos_count;

    parity_work_t *works   = NULL;
    pthread_t     *threads = NULL;
    void         **fps     = NULL;
    int           *created = NULL;
    int            par_ok  = 0;

    if (nt > 1) {
        works   = calloc(nt, sizeof(parity_work_t));
        threads = calloc(nt, sizeof(pthread_t));
        fps     = calloc(nt, sizeof(void *));
        created = calloc(nt, sizeof(int));
        par_ok  = works && threads && fps && created;

        /* One chunk per thread; scratch vectors for chunks 1..nt-1 (chunk 0
         * is the worker's, with its own vector) */
        for (unsigned t = 0; t < nt && par_ok; t++) {
            uint32_t start, count;
            journal_chunk(pos_count, nt, t, &start, &count);
            works[t].journal   = j;
            works[t].batch     = old_bm;
            works[t].positions = positions + start;
            works[t].count     = count;
            if (t == 0) {
                works[t].v = v;
                continue;
            }
            works[t].v = lr_alloc_vector((int)(nd + np), s->cfg.block_size, &fps[t]);
            if (!works[t].v)
                par_ok = 0;
        }
    }

    if (par_ok) {
        drain_wait_t wait;
        pthread_mutex_init(&wait.lock, NULL);
        cond_init_mono(&wait.cond);
        wait.left = 0;

        /* Chunks 1..nt-1 on threads of their own; one whose thread could
         * not be created runs here, after chunk 0. */
        for (unsigned t = 1; t < nt; t++) {
            works[t].wait = &wait;
            pthread_mutex_lock(&wait.lock);
            wait.left++;
            pthread_mutex_unlock(&wait.lock);
            created[t] = pthread_create(&threads[t], NULL,
                                        parity_worker_thread, &works[t]) == 0;
            if (!created[t]) {
                pthread_mutex_lock(&wait.lock);
                wait.left--;
                pthread_mutex_unlock(&wait.lock);
                works[t].wait = NULL;
            }
        }
        works[0].duties = 1;
        parity_worker_thread(&works[0]);
        for (unsigned t = 1; t < nt; t++) {
            if (!created[t]) {
                works[t].duties = 1;
                parity_worker_thread(&works[t]);
            }
        }

        /* Wait for the others, keeping up the duties meanwhile. */
        pthread_mutex_lock(&wait.lock);
        while (wait.left > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += 1;
            pthread_cond_timedwait(&wait.cond, &wait.lock, &ts);
            pthread_mutex_unlock(&wait.lock);
            worker_duties(j);
            pthread_mutex_lock(&wait.lock);
        }
        pthread_mutex_unlock(&wait.lock);
        for (unsigned t = 1; t < nt; t++)
            if (created[t])
                pthread_join(threads[t], NULL);
        pthread_cond_destroy(&wait.cond);
        pthread_mutex_destroy(&wait.lock);
    } else {
        /* One thread, or the parallel setup failed */
        for (uint32_t i = 0; i < pos_count; i++) {
            drain_position(j, old_bm, positions[i], v);
            worker_duties(j);
        }
    }

    for (unsigned t = 1; fps && t < nt; t++)
        free(fps[t]);
    free(works);
    free(threads);
    free(fps);
    free(created);
    free(positions);
}

static void fix_suspects(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);
    uint32_t *list = j->suspects;
    uint32_t  n    = j->nsuspects;
    j->suspects     = NULL;
    j->nsuspects    = 0;
    j->suspects_cap = 0;
    pthread_mutex_unlock(&j->bitmap_lock);
    if (n == 0) {
        free(list);
        return;
    }
    for (uint32_t i = 0; i < n; i++)
        parity_fix_position(j->state, list[i]);
    free(list);
    pthread_mutex_lock(&j->bitmap_lock);
    j->retry_pending = 1;
    j->wake_pending  = 1;
    pthread_mutex_unlock(&j->bitmap_lock);
}

static void *worker_thread(void *arg)
{
    lr_journal *j = (lr_journal *)arg;
    lr_state   *s = j->state;

    /* Allocate scratch vector once for parity recomputation */
    unsigned nd = s->drive_count;
    unsigned np = s->parity ? s->parity->levels : 0;
    void    *freeptr = NULL;
    void   **v = NULL;

    if (nd > 0 && np > 0) {
        v = lr_alloc_vector((int)(nd + np), s->cfg.block_size, &freeptr);
        if (!v)
            fprintf(stderr, "journal: ERROR: out of memory for the parity "
                            "scratch blocks; no parity is updated until the "
                            "next mount\n");
    }

    j->last_save_ms = now_ms();
    j->last_sync_ms = j->last_save_ms;
    time_t   last_drive_chk = mono_s();
    time_t   last_space_chk = mono_s();
    uint32_t stale_reported = 0;
    int      resync_more    = 0;

    pthread_mutex_lock(&j->bitmap_lock);
    j->retry_delay = LR_STALE_RETRY_S;
    pthread_mutex_unlock(&j->bitmap_lock);

    while (1) {
        /* Wait for wake signal or interval timeout.
         * Use min(interval_ms, save_interval_s * 1000) so the save fires
         * within save_interval_s seconds even if not signalled externally. */
        unsigned sleep_ms = j->interval_ms;
        if (j->save_interval_s > 0 && j->save_interval_s * 1000 < sleep_ms)
            sleep_ms = j->save_interval_s * 1000;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec  += sleep_ms / 1000;
        ts.tv_nsec += (sleep_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }

        /* Sleep only if nothing was requested while we were busy.  A
         * condition signal sent when nobody is waiting is lost, so each
         * request also leaves a flag that is checked here. */
        pthread_mutex_lock(&j->bitmap_lock);
        if (j->running && !j->wake_pending && !resync_more &&
            !j->scrub_pending && !j->repair_pending)
            pthread_cond_timedwait(&j->wake_cond, &j->bitmap_lock, &ts);
        j->wake_pending = 0;
        resync_more = 0;
        /* A scrub or repair asked for, by signal or otherwise: started
         * further down, after this cycle's drain. */
        int want_repair = j->repair_pending;
        int want_scrub  = j->scrub_pending;
        j->scrub_pending  = 0;
        j->repair_pending = 0;

        if (!j->running) {
            if (want_repair || want_scrub)
                fprintf(stderr, "journal: the %s asked for was not run: the "
                                "filesystem is unmounting\n",
                        want_repair ? "repair" : "scrub");
            pthread_cond_broadcast(&j->drain_cond);
            pthread_mutex_unlock(&j->bitmap_lock);
            break;
        }
        pthread_mutex_unlock(&j->bitmap_lock);

        /* Periodic checkpoint, when due — done BEFORE the swap so the saved
         * bitmap contains the dirty positions that are about to be drained.
         * Namespace changes logged since the last cycle become durable here
         * at the latest. */
        worker_duties(j);
        intent_sync(s);

        /* A drive treated as missing that has its marker again (its disk
         * was mounted) is taken back, and what it held up is retried. */
        time_t cycle_time = mono_s();
        int    drives_back = 0;
        if (cycle_time - last_drive_chk >= LR_STALE_RETRY_S) {
            last_drive_chk = cycle_time;
            drives_back = drive_recheck_absent(s) > 0;
        }
        if (__atomic_exchange_n(&s->drive_answered, 0, __ATOMIC_ACQ_REL)) {
            drives_back = 1;        /* a hung drive answers again (dcall.c) */
            drive_sweep_gone(s);    /* (drive_recheck_absent does this too) */
        }

        /* A parity volume that was full: has room been made? */
        int space_back = 0;
        if (s->parity && __atomic_load_n(&s->parity->nospace, __ATOMIC_RELAXED) &&
            cycle_time - last_space_chk >= LR_STALE_RETRY_S) {
            last_space_chk = cycle_time;
            if (parity_has_space(s->parity)) {
                __atomic_store_n(&s->parity->nospace, 0, __ATOMIC_RELAXED);
                fprintf(stderr, "journal: the parity volume(s) have room "
                                "again; files can grow\n");
                space_back = 1;
            }
        }

        /* Atomically swap out the bitmap */
        pthread_mutex_lock(&j->bitmap_lock);

        /* Positions an earlier drain could not update are tried again: at
         * once when asked (a rebuild has just put data back) or when what
         * held them up may be gone, otherwise after a delay that grows
         * while tries achieve nothing.  Not while an fsync is waiting,
         * unless asked: it would wait for all of them. */
        int      had_stale    = j->stale != NULL;
        int      retry        = 0;
        int      put_back     = 0;
        uint32_t stale_before = 0;
        if (j->stale) {
            int now = j->retry_pending || drives_back || space_back;
            if (now)
                j->retry_delay = LR_STALE_RETRY_S;
            if (now || (cycle_time >= j->next_retry && j->flush_waiters == 0)) {
                stale_before = bm_count(j->stale, j->stale_words);
                /* Out of memory: they stay stale, and are tried later. */
                retry = bm_merge(&j->bitmap, &j->bitmap_words,
                                 j->stale, j->stale_words) == 0;
            }
        }
        j->retry_pending = 0;

        uint64_t *old_bm    = j->bitmap;
        uint32_t  old_words = j->bitmap_words;
        j->bitmap       = NULL;
        j->bitmap_words = 0;
        uint64_t  my_seq = ++j->swap_seq;

        if (np == 0 || bm_is_empty(old_bm, old_words)) {
            /* Nothing to do, or no parity to do it to */
            free(old_bm);
            old_bm = NULL;
        } else if (!v) {
            /* Parity is configured but there was no memory for the scratch
             * blocks: the positions cannot be drained, and must not be
             * forgotten either.  They stay stale (and in the bitmap file). */
            if (bm_merge(&j->stale, &j->stale_words, old_bm, old_words) != 0)
                journal_lost(j);
            free(old_bm);
            old_bm = NULL;
        } else if (!(j->unsynced = bm_dup(old_bm, old_words))) {
            /* No memory for the copy the bitmap file needs while the batch
             * is drained: put it back and try next cycle. */
            j->bitmap       = old_bm;
            j->bitmap_words = old_words;
            old_bm   = NULL;
            retry    = 0;
            put_back = 1;
        } else {
            /* The batch speaks for its positions from here on: publish it
             * for journal_position_stale and take them out of the stale
             * set, which gets back whatever fails again.  Mark processing
             * before releasing the lock so journal_flush can't see a false
             * "empty + idle" window between the swap and the parity writes. */
            j->unsynced_words = old_words;
            for (uint32_t w = 0; w < old_words && w < j->stale_words; w++)
                j->stale[w] &= ~old_bm[w];
            for (unsigned p = 0; p < LR_LEV_MAX; p++)
                for (uint32_t w = 0; w < old_words && w < j->lvl_words[p]; w++)
                    j->lvl_stale[p][w] &= ~old_bm[w];
            j->inflight       = old_bm;
            j->inflight_words = old_words;
            j->processing     = 1;
        }
        pthread_mutex_unlock(&j->bitmap_lock);

        /* Process each dirty position.  drain_position clears a position's
         * bit in old_bm once its parity is written.  Then make the writes
         * durable: until then the whole batch stays in the bitmap file. */
        uint32_t sync_failed = 0;
        if (old_bm) {
            drain_batch(j, old_bm, old_words, v);
            sync_failed = parity_sync(s->parity);
            if (s->sums)
                sums_sync(s);
        }

        /* Whatever is left in the batch could not be updated: keep it as
         * stale.  Then clear the processing flag and wake flush waiters,
         * which wait for the attempt, not for it to succeed. */
        pthread_mutex_lock(&j->bitmap_lock);
        if (old_bm) {
            uint32_t valid = __atomic_load_n(&s->parity_valid, __ATOMIC_RELAXED);
            if (sync_failed & ~valid)
                __atomic_fetch_or(&j->resync_spoiled, sync_failed & ~valid,
                                  __ATOMIC_RELAXED);
            if (sync_failed & valid)
                sync_failed_stale(j, old_bm, j->unsynced, old_words,
                                  sync_failed & valid);
            if (bm_merge(&j->stale, &j->stale_words, old_bm, old_words) != 0)
                journal_lost(j);
            j->inflight       = NULL;
            j->inflight_words = 0;
            free(old_bm);
            free(j->unsynced);
            j->unsynced       = NULL;
            j->unsynced_words = 0;
        }
        uint32_t parked = park_failing_levels(j);
        uint32_t nstale = bm_count(j->stale, j->stale_words);
        if (nstale == 0) {
            free(j->stale);
            j->stale       = NULL;
            j->stale_words = 0;
            for (unsigned p = 0; p < LR_LEV_MAX; p++) {
                free(j->lvl_stale[p]);
                j->lvl_stale[p] = NULL;
                j->lvl_words[p] = 0;
            }
            j->retry_delay = LR_STALE_RETRY_S;
        } else if (retry) {
            /* No better for trying: wait longer before the next try. */
            if (nstale >= stale_before) {
                j->retry_delay *= 2;
                if (j->retry_delay > LR_STALE_RETRY_MAX_S)
                    j->retry_delay = LR_STALE_RETRY_MAX_S;
            } else {
                j->retry_delay = LR_STALE_RETRY_S;
            }
            j->next_retry = cycle_time + (time_t)j->retry_delay;
        } else if (!had_stale) {
            j->next_retry = cycle_time + (time_t)j->retry_delay;
        }
        j->stale_count = nstale;
        int lost = j->lost;
        j->lost = 0;
        int save_levels   = j->levels_changed;
        j->levels_changed = 0;
        j->processing = 0;
        /* A batch put back was not attempted: whoever waits for it goes on
         * waiting, for the cycle that does take it. */
        if (!put_back)
            j->done_seq = my_seq;
        pthread_cond_broadcast(&j->drain_cond);
        pthread_mutex_unlock(&j->bitmap_lock);

        if (lost) {
            /* journal_lost took every level out of use; a pass already
             * under way may have gone past where the lost position is. */
            j->resync_levels = 0;
            fprintf(stderr, "journal: ERROR: out of memory recording which "
                            "positions have out-of-date parity.  All parity "
                            "levels are taken out of use and rewritten in "
                            "full; nothing can be recovered until that is "
                            "done.\n");
        }

        if (parked) {
            char buf[64];
            fprintf(stderr,
                    "journal: WARNING: parity level(s) %s: too many writes "
                    "failed (%s).  Taken out of use: nothing is recovered "
                    "from them, and they are rewritten in full at the next "
                    "mount.\n",
                    level_list(parked, buf, sizeof(buf)),
                    strerror(parity_errno(s->parity, __builtin_ctz(parked))));
        }

        /* Which levels are in use has changed: the content file must say so
         * before anything relies on a level that is no longer current. */
        if (save_levels)
            journal_checkpoint(s);

        if (nstale != stale_reported) {
            if (nstale > 0)
                fprintf(stderr,
                        "journal: WARNING: parity is stale at %u position(s): "
                        "data there could not be read, or a parity write "
                        "failed. Blocks at those positions may not be "
                        "recoverable until the data is back and parity has "
                        "been recomputed.\n",
                        nstale);
            else
                fprintf(stderr,
                        "journal: parity is current again at all positions\n");
            stale_reported = nstale;
        }

        /* Positions the drain left alone over a block that does not match
         * its checksum: looked at again with writes held off, and tried
         * again at once whatever came of it. */
        fix_suspects(j);

        /* Whole levels waiting to be written */
        resync_step(j, v, &resync_more);

        /* Scrub / repair if requested: handed to its own thread, so drains,
         * saves and flushes go on while it runs. */
        if (want_repair || want_scrub)
            start_signal_scrub(j, want_repair);
    }

    free(freeptr);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                           */
/* ------------------------------------------------------------------ */

int journal_init(lr_journal *j, struct lr_state *s, unsigned interval_ms,
                 unsigned nthreads)
{
    memset(j, 0, sizeof(*j));
    j->state            = s;
    j->interval_ms      = interval_ms > 0 ? interval_ms : 5000;
    j->save_interval_s  = s->cfg.bitmap_interval_s > 0 ? s->cfg.bitmap_interval_s : 300;
    j->nthreads         = nthreads > 0 ? nthreads : 1;
    j->running          = 1;

    if (pthread_mutex_init(&j->bitmap_lock, NULL) != 0)
        return -1;
    if (cond_init_mono(&j->wake_cond) != 0) {
        pthread_mutex_destroy(&j->bitmap_lock);
        return -1;
    }
    if (pthread_cond_init(&j->drain_cond, NULL) != 0) {
        pthread_cond_destroy(&j->wake_cond);
        pthread_mutex_destroy(&j->bitmap_lock);
        return -1;
    }
    if (pthread_mutex_init(&j->save_lock, NULL) != 0) {
        pthread_cond_destroy(&j->drain_cond);
        pthread_cond_destroy(&j->wake_cond);
        pthread_mutex_destroy(&j->bitmap_lock);
        return -1;
    }
    return 0;
}

/* Serves SIGUSR1 and SIGUSR2 (journal_serve_signals) until signal_stop. */
static void *signal_thread_fn(void *arg)
{
    lr_journal *j = (lr_journal *)arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    for (;;) {
        int sig;
        if (sigwait(&set, &sig) != 0)
            continue;
        if (__atomic_load_n(&j->signal_stop, __ATOMIC_ACQUIRE))
            break;
        if (sig == SIGUSR2)
            journal_repair_request(j);
        else
            journal_scrub_request(j);
    }
    return NULL;
}

void journal_serve_signals(lr_journal *j)
{
    j->serve_signals = 1;
}

int journal_start(lr_journal *j)
{
    if (j->started)
        return 0;
    /* Run the first cycle at once instead of after a full interval: a
     * bitmap loaded at mount, and parity levels waiting to be written in
     * full, are what the array is unprotected by until they are dealt with. */
    pthread_mutex_lock(&j->bitmap_lock);
    j->wake_pending = 1;
    pthread_mutex_unlock(&j->bitmap_lock);
    if (lr_thread_create(&j->worker, worker_thread, j) != 0)
        return -1;
    j->started = 1;
    if (j->serve_signals) {
        if (lr_thread_create(&j->signal_thread, signal_thread_fn, j) == 0)
            j->signal_thread_started = 1;
        else
            fprintf(stderr, "journal: warning: cannot start the thread that "
                            "takes SIGUSR1 and SIGUSR2: they are ignored\n");
    }
    return 0;
}

void journal_done(lr_journal *j)
{
    /* No more requests by signal. */
    if (j->signal_thread_started) {
        __atomic_store_n(&j->signal_stop, 1, __ATOMIC_RELEASE);
        pthread_kill(j->signal_thread, SIGUSR1);
        pthread_join(j->signal_thread, NULL);
        j->signal_thread_started = 0;
    }

    /* A scrub started by signal is not waited for: tell it to stop.  It
     * is set before the worker goes so that a scrub the worker starts on
     * its way out stops at once too; the thread is joined after the worker,
     * which is the one that starts it. */
    __atomic_store_n(&j->scrub_stop, 1, __ATOMIC_RELEASE);

    if (j->started) {
        /* Signal worker to stop */
        pthread_mutex_lock(&j->bitmap_lock);
        j->running = 0;
        pthread_cond_signal(&j->wake_cond);
        pthread_mutex_unlock(&j->bitmap_lock);

        pthread_join(j->worker, NULL);
    }
    if (j->scrub_thread_started) {
        pthread_join(j->scrub_thread, NULL);
        j->scrub_thread_started = 0;
    }

    if (j->started) {

        /* Clean shutdown: the bitmap file is rewritten with whatever is
         * still out of date (nothing, normally; positions the drain could
         * not update otherwise).  Without a worker nothing was drained, so
         * the file (and the dirty positions loaded from it) must survive as
         * it is. */
        journal_bitmap_save(j);
    }

    pthread_mutex_destroy(&j->save_lock);
    pthread_mutex_destroy(&j->bitmap_lock);
    pthread_cond_destroy(&j->wake_cond);
    pthread_cond_destroy(&j->drain_cond);
    free(j->bitmap);
    free(j->stale);
    free(j->unsynced);
    for (unsigned p = 0; p < LR_LEV_MAX; p++)
        free(j->lvl_stale[p]);
    for (unsigned d = 0; d < LR_DRIVE_MAX; d++)
        touch_free(&j->touch[d]);
    free(j->touch_all);
    free(j->suspects);
    memset(j, 0, sizeof(*j));
}

void journal_mark_dirty_range(lr_journal *j, unsigned drive, uint32_t start,
                              uint32_t count)
{
    if (count == 0)
        return;
    if (drive >= j->state->drive_count)
        drive = LR_ALL_DRIVES;
    pthread_mutex_lock(&j->bitmap_lock);
    int fresh = 0, lost = 0;
    for (uint32_t i = 0; i < count; i++) {
        /* Touched first: a drain that finds the bit has the drive too. */
        if (touch_mark(j, drive, start + i))
            fresh = 1;
        int r = bm_set(&j->bitmap, &j->bitmap_words, start + i);
        if (r < 0)
            lost = 1;
        else if (r > 0)
            fresh = 1;
    }
    /* A position that was not dirty yet, or whose drive had not changed
     * there yet, goes into the intent log too: it is what tells a mount
     * after a crash where parity was being caught up (and whose checksums
     * are to be recomputed, not checked), however long ago the bitmap file
     * was saved.  One already dirty for that drive has been logged since
     * the last checkpoint, or is in the bitmap file it saved. */
    if (fresh || lost)
        intent_log_dirty(j->state, start, count, drive);
    if (lost)
        journal_lost(j);
    /* No signal here: drain is timer-driven so the periodic save fires first
     * and captures the dirty bitmap before it is drained (crash recovery).
     * Explicit drains (fsync, unmount) use journal_flush() which signals. */
    pthread_mutex_unlock(&j->bitmap_lock);
}

void journal_flush(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);

    /* No worker, nobody to wait for (the mount never came up). */
    if (!j->started || !j->running) {
        pthread_mutex_unlock(&j->bitmap_lock);
        return;
    }

    /* Every position dirty now is either in the batch being drained or in
     * the bitmap the next swap takes: wait for the end of that next batch,
     * and no longer.  Positions others dirty meanwhile are not waited for,
     * so a steady writer elsewhere cannot hold this up. */
    if (j->processing || j->retry_pending || !bitmap_is_empty(j)) {
        uint64_t target = j->swap_seq + 1;
        j->flush_waiters++;
        while (j->done_seq < target && j->running) {
            j->wake_pending = 1;
            pthread_cond_signal(&j->wake_cond);
            pthread_cond_wait(&j->drain_cond, &j->bitmap_lock);
        }
        j->flush_waiters--;
    }

    pthread_mutex_unlock(&j->bitmap_lock);
}

void journal_status(lr_journal *j, lr_journal_status *st)
{
    memset(st, 0, sizeof(*st));
    pthread_mutex_lock(&j->bitmap_lock);
    uint64_t *u = NULL;
    uint32_t  uw = 0;
    if (bm_merge(&u, &uw, j->bitmap, j->bitmap_words) == 0 &&
        bm_merge(&u, &uw, j->inflight, j->inflight_words) == 0)
        st->dirty = bm_count(u, uw);
    else
        st->dirty = bm_count(j->bitmap, j->bitmap_words);
    free(u);
    st->stale = bm_count(j->stale, j->stale_words);
    if (j->stale && j->next_retry > 0) {
        time_t now = mono_s();
        st->retry_in = j->next_retry > now ? (unsigned)(j->next_retry - now) : 0;
    }
    st->parked = j->parked;
    st->scrub  = j->scrub_running;
    pthread_mutex_unlock(&j->bitmap_lock);
    /* Owned by the worker: a snapshot is good enough for a report. */
    st->resync_levels = __atomic_load_n(&j->resync_levels, __ATOMIC_RELAXED);
    st->resync_pos    = __atomic_load_n(&j->resync_pos, __ATOMIC_RELAXED);
    st->resync_end    = __atomic_load_n(&j->resync_end, __ATOMIC_RELAXED);
}

uint32_t journal_unprotected_count(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);
    uint64_t *u = NULL;
    uint32_t  w = 0, n;
    if (bm_merge(&u, &w, j->bitmap, j->bitmap_words) == 0 &&
        bm_merge(&u, &w, j->inflight, j->inflight_words) == 0 &&
        bm_merge(&u, &w, j->stale, j->stale_words) == 0)
        n = bm_count(u, w);
    else
        n = bm_count(j->bitmap, j->bitmap_words) +
            bm_count(j->stale, j->stale_words);
    free(u);
    pthread_mutex_unlock(&j->bitmap_lock);
    return n;
}

uint32_t journal_stale_levels(lr_journal *j, uint32_t pos)
{
    uint32_t levels = 0;

    pthread_mutex_lock(&j->bitmap_lock);
    if (bm_test(j->bitmap,   j->bitmap_words,   pos) ||
        bm_test(j->inflight, j->inflight_words, pos)) {
        levels = JOURNAL_ALL_LEVELS;
    } else if (bm_test(j->stale, j->stale_words, pos)) {
        for (unsigned p = 0; p < LR_LEV_MAX; p++)
            if (bm_test(j->lvl_stale[p], j->lvl_words[p], pos))
                levels |= 1u << p;
        /* No level recorded: the data could not be read, so no level has
         * been brought up to date. */
        if (levels == 0)
            levels = JOURNAL_ALL_LEVELS;
    }
    pthread_mutex_unlock(&j->bitmap_lock);
    return levels;
}

int journal_position_stale(lr_journal *j, uint32_t pos)
{
    return journal_stale_levels(j, pos) != 0;
}

int journal_scrub_begin(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);
    int busy = j->scrub_running;
    if (!busy)
        j->scrub_running = 1;
    pthread_mutex_unlock(&j->bitmap_lock);
    return busy ? -1 : 0;
}

void journal_scrub_end(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);
    j->scrub_running = 0;
    pthread_mutex_unlock(&j->bitmap_lock);
}

void journal_retry_stale(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);
    j->retry_pending = 1;
    j->wake_pending  = 1;
    pthread_cond_signal(&j->wake_cond);
    pthread_mutex_unlock(&j->bitmap_lock);
}

int journal_set_bitmap_paths(lr_journal *j, const char *const *paths,
                             unsigned n)
{
    if (n > 8)
        n = 8;
    j->bitmap_npaths = n;
    for (unsigned i = 0; i < n; i++)
        snprintf(j->bitmap_paths[i], sizeof(j->bitmap_paths[i]), "%s", paths[i]);
    return journal_bitmap_load(j);
}

int journal_set_bitmap_path(lr_journal *j, const char *path)
{
    int r = journal_set_bitmap_paths(j, &path, 1);
    return r < 0 ? -1 : 0;
}

void journal_scrub_request(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);
    j->scrub_pending = 1;
    j->wake_pending  = 1;
    pthread_cond_signal(&j->wake_cond);
    pthread_mutex_unlock(&j->bitmap_lock);
}

void journal_repair_request(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);
    j->repair_pending = 1;
    j->wake_pending   = 1;
    pthread_cond_signal(&j->wake_cond);
    pthread_mutex_unlock(&j->bitmap_lock);
}
