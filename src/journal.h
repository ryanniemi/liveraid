#ifndef LR_JOURNAL_H
#define LR_JOURNAL_H

#include <stdint.h>
#include <pthread.h>
#include <signal.h>
#include <limits.h>
#include <time.h>

#include "config.h"

struct lr_state;

/*
 * Dirty-position bitmap + background worker thread.
 *
 * Each bit corresponds to one parity position.  When a data block is
 * written the corresponding bit is set.  A background worker thread
 * periodically drains the bitmap by calling parity_update_position()
 * for each set bit.
 *
 * Crash-consistent journal: the bitmap is saved to bitmap_path alongside
 * each periodic metadata save.  On unmount the file is deleted (clean
 * shutdown) unless stale positions remain, which are saved in it.  On remount, if the file is found, the dirty bits are merged
 * into the in-memory bitmap so stale parity positions are recomputed.
 */
typedef struct lr_journal {
    /* Bitmap — one bit per parity position */
    uint64_t       *bitmap;
    uint32_t        bitmap_words; /* current allocated words */
    pthread_mutex_t bitmap_lock;

    /* Positions whose parity is not current although a drain has tried:
     * a data block there could not be read (drive missing), or the parity
     * write failed.  Retried periodically; saved with the dirty bitmap.
     * `inflight` is the batch being drained right now (owned by the worker,
     * which clears a bit as each position succeeds).  Both are guarded by
     * bitmap_lock. */
    uint64_t       *stale;
    uint32_t        stale_words;
    uint64_t       *inflight;
    uint32_t        inflight_words;
    int             retry_pending; /* retry the stale positions next cycle */

    /* Which levels a stale position is stale on.  A position whose data
     * could not be read is stale on every level and has no bit here; one
     * where only some parity writes failed has a bit for each level that
     * failed, and the other levels can still be decoded with.  Guarded by
     * bitmap_lock. */
    uint64_t       *lvl_stale[LR_LEV_MAX];
    uint32_t        lvl_words[LR_LEV_MAX];

    /* Whole levels being rewritten (see "Resync" in journal.c).  Owned by
     * the worker, except resync_spoiled, which drain threads set. */
    uint32_t        resync_levels;   /* levels the pass in progress covers */
    uint32_t        resync_pos;      /* next position of the pass */
    uint32_t        resync_end;
    time_t          resync_next_try;
    uint32_t        resync_spoiled;  /* a write to these levels failed outside the pass */
    uint32_t        resync_reported; /* failures already logged, per level */
    int             resync_data_reported;
    uint32_t        parked;          /* levels taken out of use until the next mount */
    int             levels_changed;  /* s->parity_valid changed: save the content
                                      * file.  Guarded by bitmap_lock. */

    /* Background worker */
    pthread_t       worker;
    int             started;      /* worker thread exists (journal_start) */
    int             running;
    int             processing;   /* 1 while worker is computing parity */
    int             wake_pending; /* a cycle was requested; guarded by bitmap_lock.
                                   * Lets a request made while the worker is busy
                                   * survive until it would next go to sleep. */
    pthread_cond_t  wake_cond;
    pthread_cond_t  drain_cond;   /* signalled when processing==0 and bitmap empty */
    unsigned        interval_ms;     /* default sleep between sweeps */
    unsigned        save_interval_s; /* seconds between periodic metadata+bitmap saves */

    /* Persistent crash journal */
    char            bitmap_path[PATH_MAX]; /* on-disk dirty-bitmap file; "" = disabled */

    /* Parity drain parallelism */
    unsigned        nthreads;  /* number of threads to use when draining dirty positions */

    /* Scrub / repair */
    volatile sig_atomic_t scrub_pending;  /* set by SIGUSR1 handler */
    volatile sig_atomic_t repair_pending; /* set by SIGUSR2 handler */
    int             scrub_running;        /* one scrub at a time; guarded by bitmap_lock */
    pthread_t       scrub_thread;         /* runs a scrub asked for by signal */
    int             scrub_thread_started;
    int             scrub_thread_repair;
    volatile int    scrub_stop;           /* tells that thread to give up */

    /* One save of the bitmap file at a time. */
    pthread_mutex_t save_lock;

    struct lr_state *state;
} lr_journal;

/*
 * journal_init sets the journal up without creating a thread, so it is safe
 * to call before the process daemonizes (fork keeps only the calling
 * thread).  journal_start creates the worker; call it from the process that
 * serves the filesystem (the FUSE init callback).  Positions can be marked
 * dirty in between; journal_flush returns at once until the worker exists.
 */
int  journal_init(lr_journal *j, struct lr_state *s, unsigned interval_ms,
                  unsigned nthreads);
int  journal_start(lr_journal *j);
void journal_done(lr_journal *j);

/*
 * Split `total` items into `parts` contiguous chunks whose sizes differ by
 * at most one; returns chunk `t` (0-based).  Requires parts >= 1; chunks
 * are non-empty when parts <= total.
 */
void journal_chunk(uint32_t total, unsigned parts, unsigned t,
                   uint32_t *start, uint32_t *count);

/* Mark positions [start, start+count) as dirty. */
void journal_mark_dirty_range(lr_journal *j, uint32_t start, uint32_t count);

/* Block until a drain has been attempted for every dirty position.
 * Positions it could not update are kept as stale, not waited for. */
void journal_flush(lr_journal *j);

/*
 * On which parity levels is `pos` out of date?  Bit p set means level p+1
 * must not be decoded with.  Every bit is set (JOURNAL_ALL_LEVELS) while the
 * position is dirty, being drained, or stale because its data could not be
 * read; where only some parity writes failed, only those levels are set.
 * Works on a journal that was never started (offline rebuild), where it
 * reports the positions loaded from the bitmap file.
 */
#define JOURNAL_ALL_LEVELS 0xFFFFFFFFu
uint32_t journal_stale_levels(lr_journal *j, uint32_t pos);

/* Is the parity at `pos` out of date on any level? */
int  journal_position_stale(lr_journal *j, uint32_t pos);

/*
 * Save the bitmap file now (dirty, in-flight and stale positions).  Returns
 * 0 on success or when there is no path, -1 if the file could not be
 * written (the old file, if any, is left as it was).
 */
int  journal_save_bitmap(lr_journal *j);

/*
 * Checkpoint: save the bitmap, then the content file, then cut the intent
 * log back to its header, all under state_lock (taken here, for reading) so
 * no change to the namespace or to the dirty set can fall between the three.
 * The order matters: a log record may only be dropped once the positions it
 * touched are in the saved bitmap (or drained) and its effect is in the
 * content file.
 *
 * Returns what metadata_save returned (0 all paths, 1 some), or -1 if the
 * bitmap or every content path could not be written; the log is then left
 * as it is.
 */
int  journal_checkpoint(lr_journal *j);

/*
 * At most one scrub or repair runs at a time.  journal_scrub_begin returns 0
 * and reserves the slot, or -1 if one is already running; journal_scrub_end
 * gives it back.  The control thread uses these around parity_scrub.
 */
int  journal_scrub_begin(lr_journal *j);
void journal_scrub_end(lr_journal *j);

/* Ask the worker to retry the stale positions now (data has come back). */
void journal_retry_stale(lr_journal *j);

/*
 * Set the path for the on-disk dirty-bitmap file and load any existing
 * bitmap (crash recovery).  Call after journal_init, before journal_start.
 *
 * Returns 0 if there was no file or it was loaded.  Returns -1 if a file is
 * there but cannot be used (damaged, unreadable, out of memory): the
 * positions with stale parity are then unknown, and the caller must treat
 * all parity as out of date.
 */
int  journal_set_bitmap_path(lr_journal *j, const char *path);

/* Request a full parity scrub (also triggerable via SIGUSR1). */
void journal_scrub_request(lr_journal *j);

/* Request a full parity repair/resync (also triggerable via SIGUSR2).
 * Like scrub, but overwrites any mismatched parity with correct values.
 * Use after adding a new parity level or to fix parity after a crash. */
void journal_repair_request(lr_journal *j);

#endif /* LR_JOURNAL_H */
