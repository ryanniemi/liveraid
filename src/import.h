#ifndef LR_IMPORT_H
#define LR_IMPORT_H

/*
 * import — adopting what is on the data drives but not in the content file.
 *
 * Such files appear when a drive is added with data already on it, after an
 * unclean shutdown that lost the record of recent creates, or when
 * something writes to a data directory behind liveraid's back.  Unadopted,
 * they are invisible, have no parity, and block the removal of their
 * directory.
 *
 * Adopting a regular file gives it a record with its size, mode, owner and
 * mtime, and parity positions that are marked dirty, so its parity is
 * computed by the next drain.  A real symlink (liveraid keeps symlinks only
 * in the content file) becomes a symlink record and the real one is removed.
 * Other file types are left alone and counted as skipped.
 *
 * Never adopted: liveraid's own files (drive_is_reserved), rebuild temp
 * files (.lr-rebuild.*), libfuse's .fuse_hidden* files, a path that already
 * has a record (the same name on two drives keeps the first; the other is
 * counted as skipped), a path under a file or symlink record, and anything
 * on another filesystem mounted inside a data directory.
 */

#include "state.h"
#include <sys/stat.h>

typedef struct {
    unsigned files;          /* regular files adopted */
    unsigned symlinks;       /* symlinks adopted */
    unsigned skipped;        /* left alone: conflicts, other types, errors */
    unsigned temps_removed;  /* rebuild temp files removed (not live) */
} lr_import_result;

/*
 * Scan the directory `subtree` (a virtual path; "/" for everything) on each
 * drive whose bit is set in drive_mask (drives treated as missing are left
 * out) and adopt what is untracked.
 *
 * live = 0 at mount, before anything is served: rebuild temp files left by
 * an interrupted rebuild are removed, and no lock is taken.  live = 1 while
 * mounted: each adoption is made under state_lock (write) and logged in the
 * intent log, and rebuild temp files are left alone (a rebuild may be
 * writing them).
 *
 * Returns 0, or -1 when memory ran out (what was adopted stays adopted).
 */
int import_untracked(lr_state *s, const uint64_t drive_mask[4],
                     const char *subtree, int live, lr_import_result *r);

/*
 * Adopt one regular file: vpath on drive d, whose real file is real and
 * whose lstat is st.  The caller has checked that vpath is free, and holds
 * state_lock for writing.  Returns the new record, or NULL (out of memory,
 * or no parity positions left).
 */
lr_file *import_adopt_file(lr_state *s, unsigned d, const char *vpath,
                           const char *real, const struct stat *st);

/* Is vpath free for a new entry: no record at it, and none of its
 * ancestors a file or symlink?  Caller holds state_lock. */
int import_path_free(lr_state *s, const char *vpath);

#endif /* LR_IMPORT_H */
