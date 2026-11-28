#ifndef LR_JOURNAL_H
#define LR_JOURNAL_H

#include <stdint.h>
#include <pthread.h>
#include <signal.h>
#include <limits.h>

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
 * Is the parity at `pos` out of date?  True while the position is dirty,
 * being drained, or stale.  Recovery must not decode with such parity.
 * Works on a journal that was never started (offline rebuild), where it
 * reports the positions loaded from the bitmap file.
 */
int  journal_position_stale(lr_journal *j, uint32_t pos);

/* Ask the worker to retry the stale positions now (data has come back). */
void journal_retry_stale(lr_journal *j);

/*
 * Set the path for the on-disk dirty-bitmap file and load any existing
 * bitmap (crash recovery).  Call after journal_init, before journal_start.
 */
void journal_set_bitmap_path(lr_journal *j, const char *path);

/* Request a full parity scrub (also triggerable via SIGUSR1). */
void journal_scrub_request(lr_journal *j);

/* Request a full parity repair/resync (also triggerable via SIGUSR2).
 * Like scrub, but overwrites any mismatched parity with correct values.
 * Use after adding a new parity level or to fix parity after a crash. */
void journal_repair_request(lr_journal *j);

#endif /* LR_JOURNAL_H */
