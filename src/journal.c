#include "journal.h"
#include "state.h"
#include "parity.h"
#include "metadata.h"
#include "intent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

/* Seconds between attempts to update positions whose parity is stale. */
#define LR_STALE_RETRY_S 60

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

static void bm_set(uint64_t **bm, uint32_t *bm_words, uint32_t pos)
{
    uint32_t word = pos / 64;
    if (word >= *bm_words && bm_reserve(bm, bm_words, (word + 1) * 2) != 0)
        return;
    (*bm)[word] |= (uint64_t)1 << (pos % 64);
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
/* Persistent bitmap (crash journal)                                   */
/* ------------------------------------------------------------------ */

/*
 * On-disk format (little-endian):
 *   magic[4]         "LRBM"
 *   bitmap_words[4]  uint32_t
 *   bitmap data      uint64_t[bitmap_words]
 */

static int journal_bitmap_save(lr_journal *j)
{
    if (j->bitmap_path[0] == '\0')
        return 0;

    pthread_mutex_lock(&j->save_lock);

    /* Copy, under the lock, every position whose parity is not current:
     * those waiting to be drained, the batch being drained right now, and
     * those the drain could not update. */
    pthread_mutex_lock(&j->bitmap_lock);
    uint64_t *copy  = NULL;
    uint32_t  words = 0;
    int ok = bm_merge(&copy, &words, j->bitmap,   j->bitmap_words)   == 0 &&
             bm_merge(&copy, &words, j->inflight, j->inflight_words) == 0 &&
             bm_merge(&copy, &words, j->stale,    j->stale_words)    == 0;
    pthread_mutex_unlock(&j->bitmap_lock);

    int rc = -1;
    char tmp[PATH_MAX + 8]; /* +8 for ".tmp\0" with room to spare */
    snprintf(tmp, sizeof(tmp), "%s.tmp", j->bitmap_path);

    if (!ok) {
        /* Out of memory: keep whatever file is there rather than lose it. */
        fprintf(stderr, "journal: out of memory saving the bitmap file\n");
        goto out;
    }
    while (words > 0 && copy[words - 1] == 0)
        words--;
    if (words == 0) {
        /* Nothing dirty: no file means a clean state */
        if (unlink(j->bitmap_path) != 0 && errno != ENOENT)
            fprintf(stderr, "journal: cannot remove '%s': %s\n",
                    j->bitmap_path, strerror(errno));
        else
            rc = 0;
        goto out;
    }

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "journal: cannot write bitmap file '%s': %s\n",
                tmp, strerror(errno));
        goto out;
    }

    const uint8_t magic[4] = { 'L', 'R', 'B', 'M' };
    size_t  bytes = (size_t)words * sizeof(uint64_t);
    int     werr  = 0;
    if (write(fd, magic, 4) != 4 ||
        write(fd, &words, sizeof(words)) != sizeof(words))
        werr = errno ? errno : EIO;
    for (size_t done = 0; !werr && done < bytes; ) {
        ssize_t n = write(fd, (const char *)copy + done, bytes - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            werr = errno;
        } else {
            done += (size_t)n;
        }
    }
    if (!werr && fsync(fd) != 0)
        werr = errno;
    if (close(fd) != 0 && !werr)
        werr = errno;
    if (!werr && rename(tmp, j->bitmap_path) != 0)
        werr = errno;
    if (werr) {
        fprintf(stderr, "journal: failed to save bitmap '%s': %s\n",
                j->bitmap_path, strerror(werr));
        unlink(tmp);
        goto out;
    }
    rc = 0;

out:
    free(copy);
    pthread_mutex_unlock(&j->save_lock);
    return rc;
}

int journal_save_bitmap(lr_journal *j)
{
    return journal_bitmap_save(j);
}

int journal_checkpoint(lr_journal *j)
{
    lr_state *s = j->state;
    int rc = -1;

    pthread_rwlock_rdlock(&s->state_lock);
    if (journal_bitmap_save(j) == 0) {
        rc = metadata_save(s);
        if (rc >= 0)
            intent_reset(s);
    }
    pthread_rwlock_unlock(&s->state_lock);
    return rc;
}

/* Returns 0 if there is no file or it was loaded, -1 if a file is there but
 * cannot be used. */
static int journal_bitmap_load(lr_journal *j)
{
    if (j->bitmap_path[0] == '\0')
        return 0;

    int fd = open(j->bitmap_path, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT)
            return 0; /* no file = clean shutdown */
        fprintf(stderr, "journal: cannot read bitmap file '%s': %s\n",
                j->bitmap_path, strerror(errno));
        return -1;
    }

    /* Positions are 32 bits wide, so the largest bitmap is 2^26 words.  The
     * word count must also agree with the size of the file. */
    uint8_t     magic[4];
    uint32_t    words = 0;
    struct stat st;
    const char *why = NULL;
    uint64_t   *bm  = NULL;

    if (fstat(fd, &st) != 0 ||
        read(fd, magic, 4) != 4 ||
        read(fd, &words, sizeof(words)) != sizeof(words))
        why = "too short";
    else if (memcmp(magic, "LRBM", 4) != 0)
        why = "bad magic";
    else if (words == 0 || words > 0x4000000u ||
             (uint64_t)st.st_size != 8 + (uint64_t)words * sizeof(uint64_t))
        why = "size does not match its header";
    else if (!(bm = calloc(words, sizeof(uint64_t))))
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
    }
    close(fd);

    if (!why) {
        /* Merge loaded bits into the current in-memory bitmap */
        pthread_mutex_lock(&j->bitmap_lock);
        if (bm_merge(&j->bitmap, &j->bitmap_words, bm, words) != 0)
            why = "out of memory";
        pthread_mutex_unlock(&j->bitmap_lock);
    }
    free(bm);

    if (why) {
        fprintf(stderr, "journal: bitmap file '%s' cannot be used (%s)\n",
                j->bitmap_path, why);
        return -1;
    }
    fprintf(stderr,
            "journal: restored dirty bitmap from '%s' (crash recovery)\n",
            j->bitmap_path);
    return 0;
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
    pthread_rwlock_rdlock(&s->state_lock);
    int rc = parity_update_position(s, pos, v, &failed);
    pthread_rwlock_unlock(&s->state_lock);
    pthread_rwlock_unlock(&s->parity_lock);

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
        if (failed & (1u << p))
            bm_set(&j->lvl_stale[p], &j->lvl_words[p], pos);
    pthread_mutex_unlock(&j->bitmap_lock);
}

typedef struct {
    lr_journal *journal;
    uint64_t *batch;
    uint32_t *positions;
    uint32_t  count;
    void    **v;
} parity_work_t;

static void *parity_worker_thread(void *arg)
{
    parity_work_t *w = (parity_work_t *)arg;
    for (uint32_t i = 0; i < w->count; i++)
        drain_position(w->journal, w->batch, w->positions[i], w->v);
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
        if (!need || time(NULL) < j->resync_next_try)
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
        pthread_rwlock_rdlock(&s->state_lock);
        int rc = parity_update_position(s, j->resync_pos, v, &failed);
        pthread_rwlock_unlock(&s->state_lock);
        pthread_rwlock_unlock(&s->parity_lock);

        if (rc != 0) {
            if (!j->resync_data_reported)
                fprintf(stderr, "journal: parity level(s) %s cannot be "
                                "written in full while data is unreadable "
                                "(position %u); will try again\n",
                        level_list(j->resync_levels, buf, sizeof(buf)),
                        j->resync_pos);
            j->resync_data_reported = 1;
            j->resync_levels   = 0;
            j->resync_next_try = time(NULL) + LR_STALE_RETRY_S;
            return;
        }
        if (failed & j->resync_levels) {
            uint32_t lost = failed & j->resync_levels;
            fprintf(stderr, "journal: write to parity level(s) %s failed at "
                            "position %u (%s); not initialised, will be tried "
                            "again at the next mount\n",
                    level_list(lost, buf, sizeof(buf)), j->resync_pos,
                    strerror(s->parity->write_errno[__builtin_ctz(lost)]));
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

    uint32_t done = j->resync_levels;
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
    if (rc < 0)
        fprintf(stderr, "%s: out of memory, nothing checked\n", what);
    else if (repair)
        fprintf(stderr,
                "repair: %u positions checked, "
                "%u mismatches, %u fixed, %u read errors%s\n",
                result.positions_checked,
                result.parity_mismatches,
                result.parity_fixed,
                result.read_errors,
                rc > 0 ? " (stopped early)" : "");
    else
        fprintf(stderr,
                "scrub: %u positions checked, "
                "%u parity mismatches, %u read errors%s\n",
                result.positions_checked,
                result.parity_mismatches,
                result.read_errors,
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
    /* The slot was free, so an earlier thread has finished: reap it. */
    if (j->scrub_thread_started) {
        pthread_join(j->scrub_thread, NULL);
        j->scrub_thread_started = 0;
    }
    j->scrub_thread_repair = repair;
    if (lr_thread_create(&j->scrub_thread, scrub_thread_fn, j) != 0) {
        fprintf(stderr, "%s: could not start a thread; nothing checked\n",
                repair ? "repair" : "scrub");
        journal_scrub_end(j);
        return;
    }
    j->scrub_thread_started = 1;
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
    }

    time_t   last_save      = time(NULL);
    time_t   last_retry     = time(NULL);
    uint32_t stale_reported = 0;
    int      resync_more    = 0;

    while (1) {
        /* Wait for wake signal or interval timeout.
         * Use min(interval_ms, save_interval_s * 1000) so the save fires
         * within save_interval_s seconds even if not signalled externally. */
        unsigned sleep_ms = j->interval_ms;
        if (j->save_interval_s > 0 && j->save_interval_s * 1000 < sleep_ms)
            sleep_ms = j->save_interval_s * 1000;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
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

        if (!j->running) {
            pthread_mutex_unlock(&j->bitmap_lock);
            break;
        }
        pthread_mutex_unlock(&j->bitmap_lock);

        /* Periodic metadata + bitmap save — done BEFORE the swap so the saved
         * bitmap contains the dirty positions that are about to be drained.
         * This ensures crash recovery works: if the process dies after the save
         * but before (or during) the drain, those positions are re-drained on
         * the next mount. */
        if (j->save_interval_s > 0) {
            time_t now = time(NULL);
            if (now - last_save >= (time_t)j->save_interval_s) {
                journal_checkpoint(j);
                last_save = now;
            }
        }

        /* Namespace changes logged since the last cycle become durable
         * here at the latest. */
        intent_sync(s);

        /* Atomically swap out the bitmap */
        pthread_mutex_lock(&j->bitmap_lock);

        /* Positions an earlier drain could not update are tried again every
         * so often, and at once when asked (a rebuild has just put data
         * back).  Not on every cycle: each try costs a lookup and a failed
         * open per position for as long as the drive stays away. */
        time_t cycle_time = time(NULL);
        if (j->stale && (j->retry_pending ||
                         cycle_time - last_retry >= LR_STALE_RETRY_S)) {
            bm_merge(&j->bitmap, &j->bitmap_words, j->stale, j->stale_words);
            last_retry = cycle_time;
        }
        j->retry_pending = 0;

        uint64_t *old_bm    = j->bitmap;
        uint32_t  old_words = j->bitmap_words;
        j->bitmap       = NULL;
        j->bitmap_words = 0;

        if (np == 0 || bm_is_empty(old_bm, old_words)) {
            /* Nothing to do, or no parity to do it to */
            free(old_bm);
            old_bm = NULL;
        } else if (!v) {
            /* Parity is configured but there was no memory for the scratch
             * blocks: the positions cannot be drained, and must not be
             * forgotten either.  They stay stale (and in the bitmap file). */
            if (bm_merge(&j->stale, &j->stale_words, old_bm, old_words) != 0)
                fprintf(stderr, "journal: out of memory recording positions "
                                "with stale parity; run a repair\n");
            free(old_bm);
            old_bm = NULL;
        } else {
            /* The batch speaks for its positions from here on: publish it
             * for journal_position_stale and take them out of the stale
             * set, which gets back whatever fails again.  Mark processing
             * before releasing the lock so journal_flush can't see a false
             * "empty + idle" window between the swap and the parity writes. */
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
         * bit in old_bm once its parity is written. */
        if (old_bm) {
            unsigned nt = j->nthreads > 0 ? j->nthreads : 1;

            /* Collect the positions */
            uint32_t pos_count = bm_count(old_bm, old_words);
            uint32_t *positions = malloc((size_t)pos_count * sizeof(uint32_t));
            if (positions) {
                uint32_t idx = 0;
                for (uint32_t w = 0; w < old_words; w++) {
                    uint64_t word = old_bm[w];
                    while (word) {
                        int bit = __builtin_ctzll(word);
                        positions[idx++] = w * 64 + (uint32_t)bit;
                        word &= word - 1;
                    }
                }
            }

            if (nt > pos_count) nt = pos_count;

            parity_work_t *works   = NULL;
            pthread_t     *threads = NULL;
            void         **fps     = NULL;
            int            par_ok  = 0;

            if (positions && nt > 1) {
                works   = malloc(nt * sizeof(parity_work_t));
                threads = malloc((nt - 1) * sizeof(pthread_t));
                fps     = calloc(nt, sizeof(void *));
                par_ok  = works && threads && fps;

                /* One chunk per thread; scratch vectors for threads 1..nt-1 */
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
                    works[t].v = lr_alloc_vector((int)(nd + np),
                                     s->cfg.block_size, &fps[t]);
                    if (!works[t].v) par_ok = 0;
                }
            }

            if (par_ok) {
                /* Spawn threads 1..nt-1, run chunk 0 inline; a chunk whose
                 * thread could not be created is run here too. */
                int *created = calloc(nt - 1, sizeof(int));
                for (unsigned t = 1; t < nt; t++) {
                    if (created)
                        created[t-1] = (pthread_create(&threads[t-1], NULL,
                                        parity_worker_thread, &works[t]) == 0);
                }
                parity_worker_thread(&works[0]);
                for (unsigned t = 1; t < nt; t++) {
                    if (created && created[t-1])
                        pthread_join(threads[t-1], NULL);
                    else
                        parity_worker_thread(&works[t]);
                }
                free(created);
            } else if (positions) {
                /* One thread, or the parallel setup failed */
                for (uint32_t i = 0; i < pos_count; i++)
                    drain_position(j, old_bm, positions[i], v);
            } else {
                /* No memory for the position list: walk the bitmap */
                for (uint32_t w = 0; w < old_words; w++) {
                    uint64_t word = old_bm[w];
                    while (word) {
                        int bit = __builtin_ctzll(word);
                        word &= word - 1;
                        drain_position(j, old_bm, w * 64 + (uint32_t)bit, v);
                    }
                }
            }

            for (unsigned t = 1; fps && t < nt; t++)
                free(fps[t]);
            free(works);
            free(threads);
            free(fps);
            free(positions);
        }

        /* Whatever is left in the batch could not be updated: keep it as
         * stale.  Then clear the processing flag and wake flush waiters,
         * which wait for the attempt, not for it to succeed. */
        pthread_mutex_lock(&j->bitmap_lock);
        if (old_bm) {
            if (bm_merge(&j->stale, &j->stale_words, old_bm, old_words) != 0)
                fprintf(stderr, "journal: out of memory recording positions "
                                "with stale parity; run a repair\n");
            j->inflight       = NULL;
            j->inflight_words = 0;
            free(old_bm);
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
        }
        int save_levels   = j->levels_changed;
        j->levels_changed = 0;
        j->processing = 0;
        pthread_cond_broadcast(&j->drain_cond);
        pthread_mutex_unlock(&j->bitmap_lock);

        if (parked) {
            char buf[64];
            fprintf(stderr,
                    "journal: WARNING: parity level(s) %s: too many writes "
                    "failed (%s).  Taken out of use: nothing is recovered "
                    "from them, and they are rewritten in full at the next "
                    "mount.\n",
                    level_list(parked, buf, sizeof(buf)),
                    strerror(s->parity->write_errno[__builtin_ctz(parked)]));
        }

        /* Which levels are in use has changed: the content file must say so
         * before anything relies on a level that is no longer current. */
        if (save_levels)
            journal_checkpoint(j);

        if (nstale != stale_reported) {
            if (nstale > 0)
                fprintf(stderr,
                        "journal: parity is stale at %u position(s): data "
                        "there could not be read, or a parity write failed. "
                        "Blocks at those positions may not be recoverable "
                        "until the data is back and parity has been "
                        "recomputed.\n",
                        nstale);
            else
                fprintf(stderr,
                        "journal: parity is current again at all positions\n");
            stale_reported = nstale;
        }

        /* Whole levels waiting to be written */
        resync_step(j, v, &resync_more);

        /* Scrub / repair if requested: handed to its own thread, so drains,
         * saves and flushes go on while it runs. */
        if (j->repair_pending || j->scrub_pending) {
            int do_repair    = j->repair_pending;
            j->scrub_pending  = 0;
            j->repair_pending = 0;
            start_signal_scrub(j, do_repair);
        }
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
    if (pthread_cond_init(&j->wake_cond, NULL) != 0) {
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
    return 0;
}

void journal_done(lr_journal *j)
{
    /* A scrub started by signal is not waited for: tell it to stop. */
    if (j->scrub_thread_started) {
        j->scrub_stop = 1;
        pthread_join(j->scrub_thread, NULL);
        j->scrub_thread_started = 0;
    }

    if (j->started) {
        /* Signal worker to stop */
        pthread_mutex_lock(&j->bitmap_lock);
        j->running = 0;
        pthread_cond_signal(&j->wake_cond);
        pthread_mutex_unlock(&j->bitmap_lock);

        pthread_join(j->worker, NULL);

        /* Clean shutdown: remove the persistent bitmap file, unless there
         * are positions whose parity could not be brought up to date; those
         * are saved for the next mount to retry.  Without a worker nothing
         * was drained, so the file (and the dirty positions loaded from it)
         * must survive as it is. */
        journal_bitmap_save(j);
    }

    pthread_mutex_destroy(&j->save_lock);
    pthread_mutex_destroy(&j->bitmap_lock);
    pthread_cond_destroy(&j->wake_cond);
    pthread_cond_destroy(&j->drain_cond);
    free(j->bitmap);
    free(j->stale);
    for (unsigned p = 0; p < LR_LEV_MAX; p++)
        free(j->lvl_stale[p]);
    memset(j, 0, sizeof(*j));
}

void journal_mark_dirty_range(lr_journal *j, uint32_t start, uint32_t count)
{
    pthread_mutex_lock(&j->bitmap_lock);
    for (uint32_t i = 0; i < count; i++)
        bm_set(&j->bitmap, &j->bitmap_words, start + i);
    /* No signal here: drain is timer-driven so the periodic save fires first
     * and captures the dirty bitmap before it is drained (crash recovery).
     * Explicit drains (fsync, unmount) use journal_flush() which signals. */
    pthread_mutex_unlock(&j->bitmap_lock);
}

void journal_flush(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);

    /* No worker, nobody to wait for (the mount never came up). */
    if (!j->started) {
        pthread_mutex_unlock(&j->bitmap_lock);
        return;
    }

    /* Wait until both the bitmap is empty AND the worker has finished
     * processing the batch it swapped out.  Ask for a cycle before each
     * wait: positions marked dirty during a drain need another one. */
    while (j->processing || j->retry_pending || !bitmap_is_empty(j)) {
        j->wake_pending = 1;
        pthread_cond_signal(&j->wake_cond);
        pthread_cond_wait(&j->drain_cond, &j->bitmap_lock);
    }

    pthread_mutex_unlock(&j->bitmap_lock);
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

int journal_set_bitmap_path(lr_journal *j, const char *path)
{
    snprintf(j->bitmap_path, sizeof(j->bitmap_path), "%s", path);
    return journal_bitmap_load(j); /* restore dirty positions from previous run */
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
