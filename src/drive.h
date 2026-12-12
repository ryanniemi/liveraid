#ifndef LR_DRIVE_H
#define LR_DRIVE_H

#include "state.h"

/*
 * Array and drive identity.
 *
 * Every array has a random ID, saved in the content file (`# array_id:`)
 * and in the header of each parity file.  Every data drive carries a marker
 * file in its root directory naming the array and the drive:
 *
 *   <drive dir>/.liveraid-drive
 *     liveraid drive
 *     array: <array id>
 *     name: <drive name>
 *
 * The marker is how liveraid tells a drive's disk from the directory a
 * disk is mounted on: an unmounted mountpoint, or another drive's disk
 * mounted there, has no marker or the wrong one.  A drive without its
 * marker is treated as missing: its files are read through parity, and
 * nothing new is placed on it.
 */

#define LR_DRIVE_MARKER ".liveraid-drive"

/* Fill out[33] with a new random array ID (32 hex digits).  0 or -1. */
int  drive_new_array_id(char out[33]);

/* What a drive's marker says. */
enum {
    LR_MARK_OK = 0,       /* this array, this drive */
    LR_MARK_NONE,         /* no marker (the directory may not exist either) */
    LR_MARK_UNREADABLE,   /* there, but cannot be read (I/O error, permission) */
    LR_MARK_OTHER_DRIVE,  /* this array, another drive's name */
    LR_MARK_OTHER_ARRAY,  /* another array */
    LR_MARK_GARBAGE       /* not a liveraid marker */
};

/* Read drive d's marker.  If `other` is not NULL it receives the name
 * found in a marker that is not this drive's (up to 63 bytes). */
int  drive_marker_status(lr_state *s, unsigned d, char *other);

/* Write drive d's marker (temp file, fsync, rename).  0 or -1. */
int  drive_write_marker(const lr_state *s, unsigned d);

/*
 * At mount, after the content file is loaded: check every drive.
 *
 *  - marker OK: present;
 *  - directory missing, marker unreadable, or no marker on a drive that
 *    has files: missing (s->drives[d].absent), with a message;
 *  - no marker on a drive with no files: a new drive; if init_new the
 *    marker is written and bit d is set in *initialised;
 *  - another drive's or array's marker, or a file that is not a marker:
 *    refuse to start (returns -1).
 *
 * Sets s->markers_checked, which turns on the checks in drive_usable.
 */
int  drive_check_all(lr_state *s, uint64_t initialised[4], int init_new);

/*
 * For placement: may a new file go on drive d now?  Not if it is missing,
 * or if its marker has gone since mount (the disk was unmounted under the
 * array), in which case it is marked missing and a message is printed.
 * Always 1 when drive_check_all has not run (unit tests).
 */
int  drive_usable(lr_state *s, unsigned d);

/*
 * For the journal worker: look again at missing drives whose marker may
 * have come back (the disk was mounted after the array).  Returns the
 * number of drives that are present again.
 */
unsigned drive_recheck_absent(lr_state *s);

/*
 * Directories removed through the mount while a drive was missing or hung
 * (lr_gone): on each drive that is present now, what is left of them is
 * removed, unless records want the path again.  A tree that holds files the
 * array does not know of is left (with a message).  Run when markers have
 * been checked (drive_check_all) and whenever a drive is back.  Takes
 * state_lock for writing.  Returns the number of directories removed.
 */
unsigned drive_sweep_gone(lr_state *s);

/* Is drive d's directory the root of a mounted filesystem? 1, 0, or -1
 * if it cannot be told (the directory is missing). */
int  drive_is_mountpoint(const lr_state *s, unsigned d);

/*
 * Before a rebuild writes to drive d: is this the drive's disk?  Its
 * marker must be this drive's.  With no marker the directory must exist
 * and be a mount root (a replacement disk mounted there), or `force_init`
 * must be set; the marker is then written.  Anything else is refused.
 * Returns 0, or -1 with the reason in why[256].
 */
int  drive_prepare_rebuild(lr_state *s, unsigned d, int force_init, char *why);

/*
 * Rebuild helpers.  Temporary files are named LR_REBUILD_PREFIX + six
 * random characters, in the directory of the file being rebuilt: short
 * enough for any file name, and recognisable for cleanup.
 */
#define LR_REBUILD_PREFIX ".lr-rebuild."

/* Is the block all zeros?  A rebuild leaves such a block a hole, so a
 * sparse file comes back sparse. */
int  drive_block_is_zero(const void *buf, size_t n);

/* Create the missing directories between drive d's root and the parent of
 * real_path (never the root itself).  0, or -1 with errno set. */
int  drive_mkdirs(lr_state *s, unsigned d, const char *real_path);

/*
 * Rebuild: directories that have a record but no backing directory on any
 * drive that is present (they were only on drive d, which is being
 * rebuilt) are made on drive d, with their recorded mode, owner and mtime.
 * Takes state_lock (read); call with no lock held.  Returns how many were
 * made.
 */
int  drive_restore_dirs(lr_state *s, unsigned d);

/* Open a new temporary file beside real_path; its name goes to tmp.
 * Returns the descriptor, or -1 with errno set. */
int  drive_open_temp(const char *real_path, char *tmp, size_t tmp_sz);

/*
 * Work out which virtual paths are liveraid's own files: a content file (or
 * its .tmp, .bitmap, .bitmap.tmp, .ctrl, .lock, .log) or a parity file that
 * lies inside a data directory, and the drive marker.  Call once the config
 * is loaded.  Returns 0, or -1 when out of memory.
 */
int  drive_compute_reserved(lr_state *s);

/* Is vpath one of them? */
int  drive_is_reserved(const lr_state *s, const char *vpath);

#endif /* LR_DRIVE_H */
