#ifndef LR_INTENT_H
#define LR_INTENT_H

#include <pthread.h>
#include <limits.h>
#include <stdint.h>
#include <sys/types.h>

struct lr_state;
struct lr_file;
struct lr_dir;
struct lr_symlink;

/*
 * Intent log: the changes to the namespace since the content file was last
 * saved.
 *
 * The content file is written in full, every bitmap_interval seconds and at
 * unmount.  Between two saves every create, unlink, rename, mkdir, rmdir,
 * symlink, truncate, attribute change and change of a file's parity
 * positions is appended to `<first_content_path>.log` as it happens, in the
 * same critical section that changes the in-memory state.  So is every
 * range of positions that becomes dirty (a `dirty` record, appended under
 * the journal's bitmap_lock when a write sets a bit that was clear).
 *
 * A checkpoint (journal_checkpoint) takes its snapshot of the content file
 * and of the dirty positions, and appends a `gen` marker in the same
 * critical section; it then writes the files with no lock held.  Once they
 * are on disk the log is rewritten to hold only what came after the marker.
 * The log is removed at a clean unmount.
 *
 * A log found at mount therefore means the last shutdown was not clean.  The
 * records after the marker of the generation that was loaded are applied on
 * top of the content file, each file's recorded size is compared with the
 * real file, and every position touched on the way, or named by a dirty
 * record, is marked dirty.  See intent_recover.
 *
 * Appends are not fsynced one by one: they survive the daemon dying, which
 * is the common case.  fsync and fsyncdir on the mount sync the log, and the
 * journal worker does so every cycle, so a power failure costs at most a few
 * seconds of namespace changes that nobody asked to be made durable.
 *
 * File format (text):
 *   # liveraid log
 *   # generation: N          the content-file generation the records follow
 *   RECORD|CRC32             one per line; CRC-32 of RECORD, 8 hex digits
 *
 * Records, fields escaped as in the content file:
 *   file|...  dir|...  symlink|...   as in the content file: add or replace
 *   unlink|VPATH                     remove a file or symlink
 *   rmdir|VPATH                      remove a directory record
 *   rename|FROM|TO                   move a file, a symlink, or a directory
 *                                    with everything below it; whatever was
 *                                    at TO is replaced
 *   dirty|START|COUNT                parity at these positions may not match
 *                                    the data
 *   gen|N                            the records after this follow content
 *                                    generation N
 * Replay stops at the first line that is incomplete or fails its CRC.
 */
typedef struct lr_intent {
    int             fd;
    char            path[PATH_MAX + 8];
    pthread_mutex_t lock;
    uint64_t        appended;     /* records appended so far */
    uint64_t        synced;       /* ... of which known to be on the disk */
    int             dir_unsynced; /* the file was replaced since the last sync */
    int             failed;       /* an append or sync failed since the last reset */
    unsigned        fails;        /* failures so far */
    unsigned        mark_fails;   /* ... when the last marker was written */
} lr_intent;

typedef struct {
    int      found;      /* a log was there: the last shutdown was not clean */
    int      replayed;   /* its records applied to the loaded state */
    unsigned records;    /* how many changes to the namespace */
    unsigned dirty;      /* how many records of positions being written */
    unsigned resized;    /* files whose size on disk differed from the record */
    unsigned torn;       /* 1 if the log ended in a damaged line */
    int      other_boot; /* written during another boot of the machine (or
                          * it does not say): it went down, and records not
                          * yet synced then may be missing */
} lr_intent_recovery;

/*
 * Look for the log a previous run left at `path` and bring the state that
 * metadata_load produced up to date with it.  Call after metadata_load and
 * before anything else looks at the state.
 *
 * If there is a log: applies its records when it follows the content file
 * that was loaded (same generation), then makes every file record agree with
 * the size of its real file where that file can be seen, rebuilds the
 * position allocators from the file records, and collects the positions
 * whose parity may be wrong in s->recover_dirty for the caller to mark dirty.
 *
 * Returns 0 (and fills *out), or -1 if the log exists but cannot be read or
 * memory ran out; the state is then not to be used.
 */
int  intent_recover(struct lr_state *s, const char *path,
                    lr_intent_recovery *out);

/*
 * Start a new log at `path` for the current generation and attach it to the
 * state (s->ilog).  Call after the content file has been saved.
 * Returns 0, or -1 (message on stderr; s->ilog stays NULL).
 */
int  intent_open(struct lr_state *s, const char *path);

/* Append one record.  Caller holds state_lock; a no-op without a log. */
void intent_log_file(struct lr_state *s, const struct lr_file *f);
void intent_log_dir(struct lr_state *s, const struct lr_dir *d);
void intent_log_symlink(struct lr_state *s, const struct lr_symlink *sl);
void intent_log_unlink(struct lr_state *s, const char *vpath);
void intent_log_rmdir(struct lr_state *s, const char *vpath);
void intent_log_rename(struct lr_state *s, const char *from, const char *to);
void intent_log_gone(struct lr_state *s, const char *vpath, unsigned drive);

/*
 * Make everything appended so far durable.  Returns 0, or -1 if an append
 * or the sync failed since the log was last reset: changes made since then
 * may not survive a crash.  0 without a log.
 */
int  intent_sync(struct lr_state *s);

/* Append the record of a range of positions becoming dirty, the blocks of
 * `drive` there having changed (LR_ALL_DRIVES: any drive's): "dirty|START|
 * COUNT|DRIVE", or without the drive field for all.  Caller holds the
 * journal's bitmap_lock; a no-op without a log. */
void intent_log_dirty(struct lr_state *s, uint32_t start, uint32_t count,
                      unsigned drive);

/*
 * Append the marker of generation s->generation: what follows it describes
 * changes made after the snapshot a checkpoint is taking.  Call in the
 * critical section that takes it (state_lock for reading, and the journal's
 * bitmap_lock).  Returns the offset just past the marker, or -1 (no log, or
 * the write failed).
 */
off_t intent_mark(struct lr_state *s);

/*
 * The content file of generation `gen` (and the bitmap) are on disk: drop
 * everything before the marker at `mark`, as returned by intent_mark.  The
 * file is replaced (temp file, fsync, rename); appends wait only for the
 * switch.  With mark < 0 (the marker could not be written) nothing is done.
 * Call with the save lock held (one checkpoint at a time) and state_lock not
 * held.  Returns 0, or -1 if the log was left as it was.
 */
int  intent_compact(struct lr_state *s, off_t mark, uint64_t gen);

/*
 * Cut the log back to a header for the current generation, dropping every
 * record.  Call only when nothing can append and the content file just
 * saved holds everything (intent_open does).
 */
int  intent_reset(struct lr_state *s);

/* Close the log; with remove_file != 0 also delete it (clean shutdown). */
void intent_close(struct lr_state *s, int remove_file);

#endif /* LR_INTENT_H */
