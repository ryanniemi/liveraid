#ifndef LR_STATE_H
#define LR_STATE_H

#include "config.h"
#include "alloc.h"

#include <stdint.h>
#include <pthread.h>
#include <limits.h>
#include <sys/types.h>

#include "lr_hash.h"
#include "lr_list.h"

/*--------------------------------------------------------------------
 * Forward declarations
 *------------------------------------------------------------------*/
struct lr_parity_handle;
struct lr_journal;
struct lr_ctrl;
struct lr_dpool;

/*--------------------------------------------------------------------
 * Per-drive runtime info
 *------------------------------------------------------------------*/
typedef struct lr_drive {
    char             name[64];
    char             dir[PATH_MAX];    /* absolute path including trailing '/' */
    unsigned         idx;              /* index in state.drives[] */
    lr_pos_allocator pos_alloc;        /* per-drive parity position allocator */
    int              absent;           /* treated as missing: no marker, or its
                                        * directory is gone (see drive.h); read
                                        * and written with __atomic */
    unsigned         writers;          /* handles open for writing on files of
                                        * this drive (placement spreads new
                                        * files away from busy drives);
                                        * guarded by state_lock (write) */
    int              hung;             /* a call into it outlasted
                                        * drive_timeout and has not finished:
                                        * treated as missing (dcall.h);
                                        * __atomic */
    struct lr_dpool *pool;             /* its threads for drive calls */
} lr_drive;

/*--------------------------------------------------------------------
 * Per-file record
 *------------------------------------------------------------------*/
typedef struct lr_file {
    /* Heap strings, each at its own length (lr_file_new, lr_file_set_path,
     * lr_file_free).  Read them under state_lock: a rename replaces them. */
    char    *vpath;                 /* virtual path, e.g. "/movies/foo.mkv" */
    char    *real_path;             /* drives[drive_idx].dir + vpath */
    unsigned drive_idx;             /* index in state.drives[] */
    int64_t  size;                  /* bytes */
    uint32_t block_count;
    uint32_t parity_pos_start;      /* blocks occupy [start, start+count) */
    time_t   mtime_sec;
    long     mtime_nsec;
    mode_t   mode;              /* full st_mode, e.g. S_IFREG | 0644 */
    uid_t    uid;
    gid_t    gid;
    int      open_count;        /* number of open FUSE file handles, guarded by state_lock */
    uint32_t change_seq;        /* bumped whenever the content, size or positions change or
                                 * the file is opened; a live rebuild compares it before
                                 * putting a reconstruction in the file's place */
    int      unlinked;          /* removed from the namespace while handles were still open:
                                 * no longer in file_table/file_list, owns no parity positions,
                                 * freed when the last handle is released */

    lr_hash_node  vpath_node;       /* embedded node for file_table */
    lr_list_node  list_node;        /* embedded node for file_list */
} lr_file;

/*--------------------------------------------------------------------
 * Per-directory record (explicitly mkdir'd or had metadata changed)
 *------------------------------------------------------------------*/
typedef struct lr_dir {
    char    *vpath;                 /* heap (lr_dir_new, lr_dir_free) */
    mode_t   mode;              /* full st_mode including S_IFDIR */
    uid_t    uid;
    gid_t    gid;
    time_t   mtime_sec;
    long     mtime_nsec;

    lr_hash_node  vpath_node;   /* embedded node for dir_table */
    lr_list_node  list_node;    /* embedded node for dir_list */
} lr_dir;

/*--------------------------------------------------------------------
 * Per-symlink record (metadata-only; no drive storage, no parity)
 *------------------------------------------------------------------*/
typedef struct lr_symlink {
    char    *vpath;                 /* heap (lr_symlink_new, lr_symlink_free) */
    char    *target;                /* heap */
    time_t   mtime_sec;
    long     mtime_nsec;
    uid_t    uid;
    gid_t    gid;

    lr_hash_node  vpath_node;   /* embedded node for symlink_table */
    lr_list_node  list_node;    /* embedded node for symlink_list */
} lr_symlink;

/*--------------------------------------------------------------------
 * Position-index entry (for parity worker lookup)
 *------------------------------------------------------------------*/
typedef struct {
    uint32_t  pos_start;
    uint32_t  block_count;
    lr_file  *file;
} lr_pos_entry;

/*--------------------------------------------------------------------
 * Directory index: every directory that has records (file, symlink or
 * directory) below it, how many, and the names of its children that lead to
 * them.  Answers "is this a directory?" and "what is in it?" from the
 * records without walking all of them (state_dir_below, state_dir_children).
 *------------------------------------------------------------------*/
typedef struct lr_dchild {
    lr_hash_node node;          /* in lr_dnode.children */
    uint32_t     refs;          /* records at or below parent/name */
    char         name[];
} lr_dchild;

typedef struct lr_dnode {
    lr_hash_node node;          /* in lr_state.dnode_table */
    uint32_t     below;         /* records strictly below this directory */
    lr_hash      children;      /* name -> lr_dchild */
    char         vpath[];
} lr_dnode;

/*--------------------------------------------------------------------
 * Central state singleton
 *------------------------------------------------------------------*/
typedef struct lr_state {
    lr_config         cfg;
    lr_drive          drives[LR_DRIVE_MAX];
    unsigned          drive_count;

    lr_hash           file_table;   /* vpath → lr_file* */
    lr_list           file_list;    /* all lr_file* for iteration */

    lr_hash           dir_table;    /* vpath → lr_dir* (explicit dirs) */
    lr_list           dir_list;     /* all lr_dir* for iteration/save */

    lr_hash           symlink_table; /* vpath → lr_symlink* */
    lr_list           symlink_list;  /* all lr_symlink* for iteration/save */

    /* Directory index, kept by the insert, remove and rename functions
     * below.  dindex_bad: memory ran out keeping it; it is emptied and the
     * callers scan the record lists instead. */
    lr_hash           dnode_table;   /* vpath → lr_dnode* */
    int               dindex_bad;

    /* Bumped (atomically, under state_lock for writing) before a rename
     * moves anything on a drive.  A reader that found a real path under
     * state_lock and opened it after letting go checks it has not moved:
     * a rename changes where a file is without marking its positions
     * dirty, and a new file could be at the old path (parity.c). */
    uint64_t          path_seq;

    /* Set (atomically) when a hung drive answers again; the journal worker
     * clears it and retries what the drive held up. */
    int               drive_answered;

    /* The scrub or repair running (parity_scrub), for `status`: the
     * position it has reached and where it ends, both 0 when none runs.
     * scrub_cancel asks it to stop (`scrub-stop` on the socket); a scrub
     * clears it when it starts.  All atomic. */
    uint32_t          scrub_pos, scrub_end;
    int               scrub_cancel;

    struct lr_parity_handle *parity;
    struct lr_journal        *journal;

    pthread_rwlock_t  state_lock;

    /* Keeps parity updates and scrub apart.  A drain or resync holds it
     * shared while it reads one position's data and writes its parity; scrub
     * holds it exclusively while it reads, compares and repairs one position,
     * so a repair can never put back parity computed from data that a drain
     * has since superseded.  Taken before state_lock. */
    pthread_rwlock_t  parity_lock;

    /* Keeps data writes and recovery apart.  lr_write2 holds it shared from
     * before its pwrite until the positions are marked dirty; recovery holds
     * it exclusively, so it never decodes with data that is newer than the
     * parity it has just checked.  Taken before state_lock. */
    pthread_rwlock_t  write_lock;

    /* Random ID of the array, in the content file, the drive markers and
     * the parity file headers (see drive.h).  Empty until known. */
    char              array_id[33];
    int               markers_checked;  /* drive_check_all has run */

    /* Virtual paths at which a data directory holds one of liveraid's own
     * files (content, bitmap, socket, lock, log, parity, marker): never
     * created, renamed onto or imported (drive_compute_reserved). */
    char            **reserved;
    unsigned          nreserved;

    /* Content-file generation: one more with every save.  The loader takes
     * the valid copy with the highest generation. */
    uint64_t          generation;
    int               content_loaded;   /* a content file was found and loaded */

    /* Parity levels that are initialised and current everywhere except at
     * positions the journal reports (bit p = level p+1).  A level that is
     * new, was unavailable, failed a write, or whose file came back empty is
     * not valid until a resync has rewritten all of it; recovery uses valid
     * levels only.  Saved in the content file. */
    uint32_t          parity_valid;
    unsigned          parity_known;     /* levels the content file knew about */

    /* Set by metadata_load when a drive's place among the `data` lines is
     * not the one it had when parity was written: every level must be
     * recomputed. */
    int               drive_order_changed;

    /* Per-drive sorted position index for parity worker lookup: the files
     * that have blocks, by pos_start.  Kept up to date by
     * state_index_update / state_index_remove; pos_index_bad[d] says it
     * could not be (memory ran out) and lookups scan file_list instead
     * until a rebuild succeeds. */
    lr_pos_entry     *pos_index[LR_DRIVE_MAX];
    uint32_t          pos_index_count[LR_DRIVE_MAX];
    uint32_t          pos_index_cap[LR_DRIVE_MAX];
    unsigned char     pos_index_bad[LR_DRIVE_MAX];

    /* Round-robin drive selection counter */
    unsigned          rr_next;

    /* Control server (Unix domain socket for live rebuild), NULL if not started */
    struct lr_ctrl   *ctrl;

    /* Set to 1 by lr_destroy after metadata_save; prevents duplicate save
     * in the post-fuse_main cleanup block in main(). */
    int               metadata_saved;

    /* Set by lr_init: the filesystem was actually served.  Nothing can have
     * changed otherwise, so main() saves nothing on the way out. */
    int               mounted;

    /* Instance lock (see lock.h); -1 when not held. */
    int               lock_fd;

    /* Intent log (see intent.h); NULL when there is none. */
    struct lr_intent *ilog;

    /* Filled by intent_recover after an unclean shutdown: position ranges
     * whose parity may not match the data.  main() marks them dirty once the
     * journal exists, then frees the list. */
    lr_extent        *recover_dirty;
    unsigned          recover_dirty_count;
    unsigned          recover_dirty_cap;
} lr_state;

extern lr_state *g_state;

/* Is drive d treated as missing?  Missing (no marker, see drive.h) or hung
 * (a call into it outlasted drive_timeout, see dcall.h). */
static inline int state_drive_absent(const lr_state *s, unsigned d)
{
    return __atomic_load_n(&s->drives[d].absent, __ATOMIC_RELAXED) ||
           __atomic_load_n(&s->drives[d].hung, __ATOMIC_ACQUIRE);
}

/*--------------------------------------------------------------------
 * Lifecycle
 *------------------------------------------------------------------*/
int  state_init(lr_state *s, const lr_config *cfg);
void state_done(lr_state *s);

/*--------------------------------------------------------------------
 * File table operations (caller must hold appropriate lock)
 *------------------------------------------------------------------*/

/* Insert file into table and list. Takes ownership. */
void state_insert_file(lr_state *s, lr_file *f);

/* Remove and return file from table/list (caller frees). */
/* Take f (in the tables) out of them. */
void     state_unlink_file(lr_state *s, lr_file *f);
lr_file *state_remove_file(lr_state *s, const char *vpath);

/* Lookup by vpath. Returns NULL if not found. */
lr_file *state_find_file(lr_state *s, const char *vpath);

/*--------------------------------------------------------------------
 * Directory table operations (caller must hold appropriate lock)
 *------------------------------------------------------------------*/

void     state_insert_dir(lr_state *s, lr_dir *d);
lr_dir  *state_find_dir(lr_state *s, const char *vpath);
lr_dir  *state_remove_dir(lr_state *s, const char *vpath);

/*--------------------------------------------------------------------
 * Symlink table operations (caller must hold appropriate lock)
 *------------------------------------------------------------------*/

void        state_insert_symlink(lr_state *s, lr_symlink *sl);
lr_symlink *state_find_symlink(lr_state *s, const char *vpath);
lr_symlink *state_remove_symlink(lr_state *s, const char *vpath);
/* Give a symlink record (in the tables) a new vpath: `to`, a heap string
 * that the record takes over (made first, so that the move cannot fail). */
void        state_move_symlink(lr_state *s, lr_symlink *sl, char *to);

/*--------------------------------------------------------------------
 * Drive selection for new files
 *
 * Only drives that are present (drive_usable) and writable are chosen;
 * drives with less free space than cfg.min_free_bytes only when every
 * drive has less, and then the one with the most.  Returns UINT32_MAX when
 * no drive can take a file.  Caller holds state_lock for writing.
 *------------------------------------------------------------------*/
unsigned state_pick_drive(lr_state *s);

/* The same, leaving out the drives with skip[d] set (already tried). */
unsigned state_pick_drive_except(lr_state *s, const unsigned char *skip);

/* The policy's choice among n drives from figures already gathered:
 * usable[d] (present, writable, not skipped), free_bytes[d], writers[d]
 * (handles open for writing there).  floor is the free-space floor; r, in
 * [0, 1), draws pfrd's pick; *rr_next is the round-robin cursor.  Returns
 * UINT32_MAX when no drive is usable.  state_pick_drive_except calls it;
 * split out so the policies can be tested without real filesystems. */
unsigned state_place(int policy, uint64_t floor, unsigned n,
                     const int *usable, const uint64_t *free_bytes,
                     const unsigned *writers, double r, unsigned *rr_next);

/*--------------------------------------------------------------------
 * Block-count helper
 *------------------------------------------------------------------*/
static inline uint32_t blocks_for_size(uint64_t size, uint32_t block_size)
{
    if (size == 0) return 0;
    return (uint32_t)(size / block_size + (size % block_size != 0));
}

/* The same, without the cast: a file may need more blocks than a drive has
 * positions (2^32 - 1), and that has to be noticed, not wrapped. */
static inline uint64_t blocks_for_size64(uint64_t size, uint32_t block_size)
{
    return size / block_size + (size % block_size != 0);
}

/* The most blocks a file can have: positions are 32-bit, and UINT32_MAX is
 * the allocator's failure value. */
#define LR_MAX_FILE_BLOCKS (UINT32_MAX - 1u)

/*
 * Give f new_blocks positions on its drive, more than it has: in place when
 * the positions right after its range are free (at the high-water mark, or
 * in a free extent), so only the new blocks need parity; otherwise at a new
 * range, the old one freed.  Returns 0 with [*dstart, +*dcount) the
 * positions whose parity must be marked dirty, and [*ostart, +*ocount) the
 * old range when the file moved (*ocount is 0 otherwise): parity there
 * still encodes the file and must be recomputed too.  -EFBIG past
 * LR_MAX_FILE_BLOCKS, -ENOSPC when the position space has no room; f is
 * then as it was.  Caller holds state_lock for writing.
 */
int state_file_grow(lr_state *s, lr_file *f, uint64_t new_blocks,
                    uint32_t *dstart, uint32_t *dcount,
                    uint32_t *ostart, uint32_t *ocount);

/*--------------------------------------------------------------------
 * Position index
 *------------------------------------------------------------------*/
/* Build drive_idx's index from file_list (at load, and to recover from a
 * failed update). */
void state_rebuild_pos_index(lr_state *s, unsigned drive_idx);

/* Every drive's index at once, walking file_list twice in all (at load). */
void state_rebuild_pos_indexes(lr_state *s);

/* f's positions changed from (old_start, old_count) to its current ones (its
 * drive is unchanged): move its entry.  Nothing to do when the range is the
 * same, or both are empty.  Caller holds state_lock for writing. */
void state_index_update(lr_state *s, lr_file *f, uint32_t old_start,
                        uint32_t old_count);

/* f is leaving the file table (or giving up its positions): remove its
 * entry, for its current range.  Caller holds state_lock for writing. */
void state_index_remove(lr_state *s, lr_file *f);

/* Positions found suspect while loading (before the journal exists): kept
 * in recover_dirty, and marked dirty once the journal is set up.  Returns
 * 0, or -1 when out of memory. */
int  state_add_recover_dirty(lr_state *s, uint32_t start, uint32_t count);

/* Binary search: find file on drive_idx that has data at position pos. */
lr_file *state_find_file_at_pos(lr_state *s, unsigned drive_idx, uint32_t pos);

/*--------------------------------------------------------------------
 * Threads
 *------------------------------------------------------------------*/

/*
 * pthread_create for a background thread, with SIGTERM, SIGINT and SIGHUP
 * blocked in it.  Those must reach the thread that runs the FUSE loop: it is
 * the one whose blocking read the signal has to interrupt for the shutdown
 * to begin.
 */
int lr_thread_create(pthread_t *t, void *(*fn)(void *), void *arg);

/*--------------------------------------------------------------------
 * Whole-tree operations
 *------------------------------------------------------------------*/

/*
 * Move the record at `from` (a file, symlink or directory) and every record
 * below it to `to`: vpaths are rewritten, files get their new real path, and
 * the tables are re-keyed.  Records already at the destination are the
 * caller's to remove first.  Returns 0, or -1 when memory ran out, having
 * changed nothing.  Caller holds state_lock for writing.
 */
int state_rename_tree(lr_state *s, const char *from, const char *to);

/*
 * Records and their paths.  The constructors return NULL when memory runs
 * out; the path setters return -1 then and leave the record as it was.  A
 * record in the tables is renamed with state_unlink_file + lr_file_set_path
 * + state_insert_file, state_move_symlink or state_rename_tree, never by
 * writing its path.
 */
lr_file    *lr_file_new(lr_state *s, unsigned drive_idx, const char *vpath);
int         lr_file_set_path(lr_state *s, lr_file *f, const char *vpath);
void        lr_file_free(lr_file *f);
lr_dir     *lr_dir_new(const char *vpath);
void        lr_dir_free(lr_dir *d);
lr_symlink *lr_symlink_new(const char *vpath, const char *target);
void        lr_symlink_free(lr_symlink *sl);

/*
 * Records (files, symlinks, directory records) strictly below vpath: 1 if
 * any, 0 if none, -1 if the directory index is not in use (dindex_bad: the
 * caller must look at the record lists).  Caller holds state_lock.
 */
int state_dir_below(lr_state *s, const char *vpath);

/*
 * Call fn(name, arg) for each child of vpath that a record lies at or
 * below, in no particular order; stops when fn returns nonzero, and returns
 * that.  Returns -1 when the directory index is not in use.  Caller holds
 * state_lock.
 */
int state_dir_children(lr_state *s, const char *vpath,
                       int (*fn)(const char *name, void *arg), void *arg);

/*
 * Rebuild every drive's position allocator from the file records: the
 * positions in use are exactly those the files have, everything else below
 * the high-water mark is free.  The high-water mark is kept unless a file
 * reaches past it.  Also rebuilds the position indexes.
 */
void state_rebuild_allocators(lr_state *s);

#endif /* LR_STATE_H */
