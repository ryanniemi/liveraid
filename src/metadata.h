#ifndef LR_METADATA_H
#define LR_METADATA_H

#include "state.h"

#include <stdio.h>
#include <stdint.h>

/*
 * Load the content file into state (file_table, file_list, pos_alloc).
 *
 * Every configured content path is read and checked (complete, CRC footer
 * matches); the valid copy with the highest generation is loaded.
 *
 * Returns 0 on success.  s->content_loaded says whether a content file was
 * found: when no path has one the array is new and the state stays empty.
 *
 * Returns -1, and the state must not be used or saved, when
 *   - a content file exists but no copy is usable,
 *   - the stored block size differs from the config,
 *   - file records name a drive that is not in the config,
 *   - the file is of a newer format, or memory ran out.
 *
 * Also sets s->generation, s->parity_known, s->parity_valid and
 * s->drive_order_changed from what the file says.
 */
int metadata_load(lr_state *s);

/*
 * Save state to every path in cfg.content_paths, each atomically
 * (temp file, fsync, rename, fsync of the directory).  A path that fails
 * keeps the file it had.  Call with no lock held: it takes the save lock,
 * then state_lock (read) only while the image is built; the disk writes
 * happen with state_lock released.
 *
 * Returns 0 if every path was written, 1 if only some were, -1 if none.
 */
int metadata_save(lr_state *s);

/* The parts of a save, for a checkpoint that does more under the same
 * locks (journal.c).  Lock order: the save lock, then state_lock.
 *
 * metadata_build: the image of a new generation, into a malloc'd buffer.
 *   Caller holds the save lock and state_lock (read).  0 or -1.
 * metadata_write: that image to every content path.  Caller holds the save
 *   lock only.  Returns as metadata_save. */
/* fsync the directory holding path, so a rename into it survives a
 * crash.  0, or -1 with errno set. */
int  metadata_fsync_parent_dir(const char *path);

void metadata_save_lock(void);
void metadata_save_unlock(void);
int  metadata_build(lr_state *s, char **buf, size_t *len);
int  metadata_write(lr_state *s, const char *buf, size_t len);

/* ------------------------------------------------------------------ */
/* Records, shared with the intent log (intent.c)                      */
/* ------------------------------------------------------------------ */

/* Why a record could not be parsed. */
#define LR_REC_SHORT 1   /* fields missing */
#define LR_REC_DRIVE 2   /* names a drive that is not in the config */
#define LR_REC_LONG  3   /* a path longer than PATH_MAX */
#define LR_REC_NOMEM 4
#define LR_REC_REAL  5   /* a file whose path on its drive (drive directory
                            and vpath) would be longer than PATH_MAX */

/*
 * Parse the fields of one record: the text after "file|", "dir|" or
 * "symlink|", up to but not including the newline.  The text is modified.
 * Returns a new record that is in no table yet, or NULL with *err set.
 * For LR_REC_DRIVE and LR_REC_REAL, drive_name_out (64 bytes, may be NULL)
 * gets the drive's name.
 */
lr_file    *metadata_parse_file(lr_state *s, char *fields, int *err,
                                char *drive_name_out);
lr_dir     *metadata_parse_dir(char *fields, int *err);
lr_symlink *metadata_parse_symlink(char *fields, int *err);

/* Write one record, without the newline. */
void metadata_put_file(FILE *out, const lr_state *s, const lr_file *file);
void metadata_put_dir(FILE *out, const lr_dir *dir);
void metadata_put_symlink(FILE *out, const lr_symlink *sl);
/* A directory to remove from a drive when it is back (lr_gone):
 * "gone|DRIVE|VPATH".  metadata_parse_gone takes the text after "gone|"
 * (modified in place) and adds the entry; 0, or -1 if memory ran out (a
 * line naming no drive of the config, or no valid path, is skipped). */
void metadata_put_gone(FILE *out, const lr_state *s, const lr_gone *g);
int  metadata_parse_gone(lr_state *s, char *fields);

/* Field escaping (backslash, '|' and newline) and the footer's CRC-32. */
void     metadata_put_escaped(FILE *out, const char *str);
void     metadata_unescape(char *str);

/* Is vpath a path the mount could have made: '/' then names, none empty,
 * "." or ".."?  "/" itself only when root_ok (a record for the mount's
 * root directory).  A path that fails would name something outside the
 * drive's directory once joined to it. */
int      metadata_vpath_ok(const char *vpath, int root_ok);
uint32_t metadata_crc32(const void *buf, size_t len);

/* The same CRC over pieces: start with crc = 0, feed each piece in order. */
uint32_t metadata_crc32_update(uint32_t crc, const void *buf, size_t len);

#endif /* LR_METADATA_H */
