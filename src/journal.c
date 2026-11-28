#include "journal.h"
#include "state.h"
#include "parity.h"
#include "metadata.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

/* Seconds between attempts to update positions whose parity is stale. */
#define LR_STALE_RETRY_S 60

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

static void journal_bitmap_save(lr_journal *j)
{
    if (j->bitmap_path[0] == '\0')
        return;

    /* Copy, under the lock, every position whose parity is not current:
     * those waiting to be drained and those the drain could not update. */
    pthread_mutex_lock(&j->bitmap_lock);
    uint64_t *copy  = NULL;
    uint32_t  words = 0;
    int ok = bm_merge(&copy, &words, j->bitmap, j->bitmap_words) == 0 &&
             bm_merge(&copy, &words, j->stale,  j->stale_words)  == 0;
    pthread_mutex_unlock(&j->bitmap_lock);

    if (!ok) {
        /* Out of memory: keep whatever file is there rather than lose it. */
        free(copy);
        return;
    }
    if (bm_is_empty(copy, words)) {
        /* Nothing dirty — remove any stale file */
        unlink(j->bitmap_path);
        free(copy);
        return;
    }

    char tmp[PATH_MAX + 8]; /* +8 for ".tmp\0" with room to spare */
    snprintf(tmp, sizeof(tmp), "%s.tmp", j->bitmap_path);

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        free(copy);
        return;
    }

    const uint8_t magic[4] = { 'L', 'R', 'B', 'M' };
    if (write(fd, magic, 4) != 4 ||
        write(fd, &words, sizeof(words)) != sizeof(words) ||
        write(fd, copy, words * sizeof(uint64_t))
            != (ssize_t)(words * sizeof(uint64_t))) {
        close(fd);
        unlink(tmp);
        free(copy);
        return;
    }
    fsync(fd);
    close(fd);
    free(copy);

    if (rename(tmp, j->bitmap_path) != 0) {
        fprintf(stderr, "journal: failed to save bitmap '%s': %s\n",
                j->bitmap_path, strerror(errno));
        unlink(tmp);
    }
}

static void journal_bitmap_load(lr_journal *j)
{
    if (j->bitmap_path[0] == '\0')
        return;

    int fd = open(j->bitmap_path, O_RDONLY);
    if (fd < 0)
        return; /* no file = clean shutdown */

    uint8_t magic[4];
    uint32_t words;
    if (read(fd, magic, 4) != 4 ||
        memcmp(magic, "LRBM", 4) != 0 ||
        read(fd, &words, sizeof(words)) != sizeof(words) ||
        words == 0 || words > 0x100000 /* 64M positions max */) {
        close(fd);
        return;
    }

    uint64_t *bm = calloc(words, sizeof(uint64_t));
    if (!bm) { close(fd); return; }

    ssize_t got = read(fd, bm, words * sizeof(uint64_t));
    close(fd);

    if (got != (ssize_t)(words * sizeof(uint64_t))) {
        free(bm);
        return;
    }

    /* Merge loaded bits into the current in-memory bitmap */
    pthread_mutex_lock(&j->bitmap_lock);
    bm_merge(&j->bitmap, &j->bitmap_words, bm, words);
    pthread_mutex_unlock(&j->bitmap_lock);

    free(bm);
    fprintf(stderr,
            "journal: restored dirty bitmap from '%s' (crash recovery)\n",
            j->bitmap_path);
}

/* ------------------------------------------------------------------ */
/* Parallel parity drain                                               */
/* ------------------------------------------------------------------ */

/*
 * Recompute parity for one position of the batch being drained and, if that
 * worked, clear its bit in the batch.  Bits still set when the drain is over
 * are the positions whose parity could not be brought up to date.
 */
static void drain_position(lr_state *s, uint64_t *batch, uint32_t pos, void **v)
{
    pthread_rwlock_rdlock(&s->state_lock);
    int rc = parity_update_position(s, pos, v);
    pthread_rwlock_unlock(&s->state_lock);

    if (rc == 0)
        __atomic_fetch_and(&batch[pos / 64], ~((uint64_t)1 << (pos % 64)),
                           __ATOMIC_RELAXED);
}

typedef struct {
    lr_state *state;
    uint64_t *batch;
    uint32_t *positions;
    uint32_t  count;
    void    **v;
} parity_work_t;

static void *parity_worker_thread(void *arg)
{
    parity_work_t *w = (parity_work_t *)arg;
    for (uint32_t i = 0; i < w->count; i++)
        drain_position(w->state, w->batch, w->positions[i], w->v);
    return NULL;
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
        if (j->running && !j->wake_pending &&
            !j->scrub_pending && !j->repair_pending)
            pthread_cond_timedwait(&j->wake_cond, &j->bitmap_lock, &ts);
        j->wake_pending = 0;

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
                pthread_rwlock_rdlock(&s->state_lock);
                metadata_save(s);
                pthread_rwlock_unlock(&s->state_lock);
                journal_bitmap_save(j);
                last_save = now;
            }
        }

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

        if (!v || bm_is_empty(old_bm, old_words)) {
            /* Nothing to do, or no parity to do it to */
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
                    works[t].state     = s;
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
                    drain_position(s, old_bm, positions[i], v);
            } else {
                /* No memory for the position list: walk the bitmap */
                for (uint32_t w = 0; w < old_words; w++) {
                    uint64_t word = old_bm[w];
                    while (word) {
                        int bit = __builtin_ctzll(word);
                        word &= word - 1;
                        drain_position(s, old_bm, w * 64 + (uint32_t)bit, v);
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
        uint32_t nstale = bm_count(j->stale, j->stale_words);
        if (nstale == 0) {
            free(j->stale);
            j->stale       = NULL;
            j->stale_words = 0;
        }
        j->processing = 0;
        pthread_cond_broadcast(&j->drain_cond);
        pthread_mutex_unlock(&j->bitmap_lock);

        if (nstale != stale_reported) {
            if (nstale > 0)
                fprintf(stderr,
                        "journal: parity is stale at %u position(s): data "
                        "there could not be read, or a parity write failed. "
                        "Blocks at those positions cannot be recovered until "
                        "the data is back and parity has been recomputed.\n",
                        nstale);
            else
                fprintf(stderr,
                        "journal: parity is current again at all positions\n");
            stale_reported = nstale;
        }

        /* Scrub / repair if requested — after the drain completes */
        if (j->repair_pending || j->scrub_pending) {
            int do_repair    = j->repair_pending;
            j->scrub_pending  = 0;
            j->repair_pending = 0;
            lr_scrub_result result;
            parity_scrub(s, &result, do_repair);
            if (do_repair)
                fprintf(stderr,
                        "repair: %u positions checked, "
                        "%u mismatches, %u fixed, %u read errors\n",
                        result.positions_checked,
                        result.parity_mismatches,
                        result.parity_fixed,
                        result.read_errors);
            else
                fprintf(stderr,
                        "scrub: %u positions checked, "
                        "%u parity mismatches, %u read errors\n",
                        result.positions_checked,
                        result.parity_mismatches,
                        result.read_errors);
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
    return 0;
}

int journal_start(lr_journal *j)
{
    if (j->started)
        return 0;
    if (pthread_create(&j->worker, NULL, worker_thread, j) != 0)
        return -1;
    j->started = 1;
    return 0;
}

void journal_done(lr_journal *j)
{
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

    pthread_mutex_destroy(&j->bitmap_lock);
    pthread_cond_destroy(&j->wake_cond);
    pthread_cond_destroy(&j->drain_cond);
    free(j->bitmap);
    free(j->stale);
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

int journal_position_stale(lr_journal *j, uint32_t pos)
{
    pthread_mutex_lock(&j->bitmap_lock);
    int stale = bm_test(j->bitmap,   j->bitmap_words,   pos) ||
                bm_test(j->inflight, j->inflight_words, pos) ||
                bm_test(j->stale,    j->stale_words,    pos);
    pthread_mutex_unlock(&j->bitmap_lock);
    return stale;
}

void journal_retry_stale(lr_journal *j)
{
    pthread_mutex_lock(&j->bitmap_lock);
    j->retry_pending = 1;
    j->wake_pending  = 1;
    pthread_cond_signal(&j->wake_cond);
    pthread_mutex_unlock(&j->bitmap_lock);
}

void journal_set_bitmap_path(lr_journal *j, const char *path)
{
    snprintf(j->bitmap_path, sizeof(j->bitmap_path), "%s", path);
    journal_bitmap_load(j); /* restore dirty positions from previous run */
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
