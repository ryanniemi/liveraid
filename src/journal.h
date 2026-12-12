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
 * Crash-consistent journal: the bitmap is saved beside every content path
 * at each checkpoint, and at unmount with whatever is still out of date
 * (normally nothing: the file is then empty, never removed).  Positions
 * dirtied between checkpoints are also logged in the intent log.  On
 * remount the dirty bits from both are merged into the in-memory bitmap so
 * stale parity positions are recomputed.
 */
/* Positions per leaf of a drive's touched set (4 KiB of bits). */
#define LR_TOUCH_LEAF 32768u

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
    unsigned        retry_delay;   /* seconds between tries; grows while they fail */
    time_t          next_retry;    /* when the next try is due */
    uint32_t        stale_count;   /* stale positions after the last drain */

    /* A copy of the whole batch being drained, kept until the parity
     * written for it has been synced: until then it belongs in the bitmap
     * file even where `inflight` has had its bits cleared.  Guarded by
     * bitmap_lock. */
    uint64_t       *unsynced;
    uint32_t        unsynced_words;

    /* A dirty position could not be recorded (out of memory): every level
     * has been taken out of use, and the worker starts their rewrite over.
     * Guarded by bitmap_lock. */
    int             lost;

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
    pthread_cond_t  drain_cond;   /* signalled at the end of every cycle */
    uint64_t        swap_seq;     /* batches taken so far (one per cycle) */
    uint64_t        done_seq;     /* the last batch whose every position has
                                   * been attempted and its parity synced */
    unsigned        flush_waiters;/* journal_flush calls waiting */
    uint64_t        last_save_ms; /* worker only: last periodic checkpoint */
    uint64_t        last_sync_ms; /* worker only: last periodic intent sync */
    unsigned        interval_ms;     /* default sleep between sweeps */
    unsigned        save_interval_s; /* seconds between periodic metadata+bitmap saves */

    /* Persistent crash journal: one copy of the bitmap file per path
     * (beside each content file); none = disabled */
    char            bitmap_paths[8][PATH_MAX + 8];
    unsigned        bitmap_npaths;

    /* Parity drain parallelism */
    unsigned        nthreads;  /* number of threads to use when draining dirty positions */

    /* Scrub / repair */
    int             scrub_pending;        /* requested (socket, test, signal);   */
    int             repair_pending;       /* guarded by bitmap_lock              */
    int             scrub_running;        /* one scrub at a time; guarded by bitmap_lock */
    pthread_t       scrub_thread;         /* runs a scrub asked for by signal */
    int             scrub_thread_started;
    int             scrub_thread_repair;
    int             scrub_stop;           /* tells that thread to give up (atomic) */

    /* SIGUSR1 / SIGUSR2 served on a thread of the journal's own
     * (journal_serve_signals), from journal_start to journal_done. */
    int             serve_signals;
    pthread_t       signal_thread;
    int             signal_thread_started;
    int             signal_stop;          /* atomic */

    /* One save of the bitmap file at a time. */
    pthread_mutex_t save_lock;

    /* Which drives' blocks have changed at a position since their checksums
     * were computed (sums.h): one sparse set per drive, and touch_all for
     * positions where any drive's may have (from the bitmap file, or when a
     * set could not be grown).  A mark sets them with the dirty bit; the
     * drain takes them as it reads the position (journal_take_touched) and
     * puts them back if it cannot finish.  Guarded by bitmap_lock. */
    struct touch_set {
        uint64_t **leaf;    /* LR_TOUCH_LEAF positions each, or NULL */
        uint32_t  *count;   /* bits set in each leaf */
        uint32_t   nleaf;
    }               touch[LR_DRIVE_MAX];
    uint64_t       *touch_all;
    uint32_t        touch_all_words;
    int             touch_lost;     /* reported, and checksums made suspect */

    /* Positions the drain left alone because a block that had not changed
     * did not match its checksum: the worker looks at each again, with
     * writes held off (parity_fix_position).  Guarded by bitmap_lock. */
    uint32_t       *suspects;
    uint32_t        nsuspects, suspects_cap;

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

/* Mark positions [start, start+count) as dirty, the blocks of `drive` there
 * having changed (LR_ALL_DRIVES, from state.h: any drive's). */
void journal_mark_dirty_range(lr_journal *j, unsigned drive, uint32_t start,
                              uint32_t count);

/* The drives whose blocks at pos have changed since their checksums were
 * computed: every drive where that is not known.  take clears them (the
 * caller is about to compute the checksums), put adds them back (it could
 * not), peek leaves them. */
void journal_take_touched(lr_journal *j, uint32_t pos, lr_dmask *mask);
void journal_put_touched(lr_journal *j, uint32_t pos, const lr_dmask *mask);
void journal_peek_touched(lr_journal *j, uint32_t pos, lr_dmask *mask);

/* Positions to look at again (see suspects above). */
void journal_add_suspect(lr_journal *j, uint32_t pos);

/* Have the worker save the content file soon (something it holds, such as
 * whether the checksums are suspect, has changed). */
void journal_request_checkpoint(lr_journal *j);

/* Block until a drain has been attempted for every position that is dirty
 * when it is called, and the parity written for them synced.  Positions it
 * could not update are kept as stale, not waited for; positions dirtied
 * meanwhile are not waited for either. */
void journal_flush(lr_journal *j);

/* For the control socket's `status`. */
typedef struct {
    uint32_t dirty;          /* waiting to be drained, or being drained */
    uint32_t stale;          /* a drain could not bring them up to date */
    unsigned retry_in;       /* seconds until the stale ones are tried again */
    uint32_t parked;         /* levels out of use until the next mount */
    uint32_t resync_levels;  /* levels being written in full ... */
    uint32_t resync_pos;     /* ... how far it has got ... */
    uint32_t resync_end;     /* ... of how many positions */
    int      scrub;          /* a scrub or repair is running (signal or socket) */
} lr_journal_status;
void journal_status(lr_journal *j, lr_journal_status *st);

/* Positions whose parity is not current: dirty, being drained, or stale. */
uint32_t journal_unprotected_count(lr_journal *j);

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
 * Checkpoint of s (and of s->journal, if there is one): under state_lock
 * (read) and bitmap_lock, take an image of the content file and a copy of
 * the out-of-date positions, and put a marker in the intent log.  Then,
 * with neither held, write the bitmap file, then the content file, then
 * drop the part of the log before the marker.  The order matters: a log
 * record may only be dropped once the positions it named are in a saved
 * bitmap (or drained) and its effect is in a saved content file.
 *
 * Call with no lock held.  Returns what metadata_write returned (0 all
 * paths, 1 some), or -1 if the bitmap or every content path could not be
 * written; the log is then left as it is.
 */
struct lr_state;
int  journal_checkpoint(struct lr_state *s);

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
 * Set where the bitmap file is kept, one copy per path, and load what the
 * copies there say: the union of all of them.  Call after journal_init,
 * before journal_start.
 *
 * The file is written at every checkpoint and at a clean unmount, empty
 * when nothing is out of date; it is never removed.  So once an array has
 * a content file, no copy at all means the record of out-of-date positions
 * has been lost, not that there are none.
 *
 * Returns 0 if at least one copy was loaded, 1 if there is no copy at any
 * path, and -1 if a copy is there but cannot be used (damaged, unreadable,
 * out of memory).  For 1 (on an array with data) and -1 the positions with
 * stale parity are unknown, and the caller must treat all parity as out of
 * date.
 */
int  journal_set_bitmap_paths(lr_journal *j, const char *const *paths,
                              unsigned n);

/* One path; returns 0 for "loaded" and for "no file", -1 as above. */
int  journal_set_bitmap_path(lr_journal *j, const char *path);

/* Forget loaded positions at or past `limit` (no position is allocated
 * there, so nothing there needs parity). */
void journal_clip(lr_journal *j, uint32_t limit);

/* Request a full parity scrub (also triggerable via SIGUSR1). */
void journal_scrub_request(lr_journal *j);

/* Request a full parity repair/resync (also triggerable via SIGUSR2).
 * Like scrub, but overwrites any mismatched parity with correct values.
 * Use after adding a new parity level or to fix parity after a crash. */
void journal_repair_request(lr_journal *j);

/* Take SIGUSR1 as a scrub request and SIGUSR2 as a repair request, on a
 * thread that journal_start starts and journal_done stops (sigwait): the
 * worker is woken at once.  Call before journal_start, with both signals
 * blocked in every thread (main blocks them first thing, so the threads
 * libfuse makes inherit that); one sent before the thread runs waits. */
void journal_serve_signals(lr_journal *j);

#endif /* LR_JOURNAL_H */
