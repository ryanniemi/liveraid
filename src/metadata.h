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
 * keeps the file it had.  Callers hold state_lock (reading is enough);
 * concurrent saves are serialised here.
 *
 * Returns 0 if every path was written, 1 if only some were, -1 if none.
 */
int metadata_save(lr_state *s);

/* ------------------------------------------------------------------ */
/* Records, shared with the intent log (intent.c)                      */
/* ------------------------------------------------------------------ */

/* Why a record could not be parsed. */
#define LR_REC_SHORT 1   /* fields missing */
#define LR_REC_DRIVE 2   /* names a drive that is not in the config */
#define LR_REC_LONG  3   /* a path longer than PATH_MAX */
#define LR_REC_NOMEM 4

/*
 * Parse the fields of one record: the text after "file|", "dir|" or
 * "symlink|", up to but not including the newline.  The text is modified.
 * Returns a new record that is in no table yet, or NULL with *err set.
 * For LR_REC_DRIVE, drive_name_out (64 bytes, may be NULL) gets the name.
 */
lr_file    *metadata_parse_file(lr_state *s, char *fields, int *err,
                                char *drive_name_out);
lr_dir     *metadata_parse_dir(char *fields, int *err);
lr_symlink *metadata_parse_symlink(char *fields, int *err);

/* Write one record, without the newline. */
void metadata_put_file(FILE *out, const lr_state *s, const lr_file *file);
void metadata_put_dir(FILE *out, const lr_dir *dir);
void metadata_put_symlink(FILE *out, const lr_symlink *sl);

/* Field escaping (backslash, '|' and newline) and the footer's CRC-32. */
void     metadata_put_escaped(FILE *out, const char *str);
void     metadata_unescape(char *str);
uint32_t metadata_crc32(const void *buf, size_t len);

#endif /* LR_METADATA_H */
