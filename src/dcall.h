#pragma once

/*
 * Calls into a data drive that cannot hold up the whole mount.
 *
 * Most changes to the namespace call into a drive while holding state_lock
 * for writing, so that the table and the disk change together.  A drive that
 * hangs (rather than fails) would then stop every thread that wants the lock.
 * Each dc_* call below is made instead on a small pool of threads that belongs
 * to the drive, and the caller waits at most cfg.drive_timeout_s seconds.
 * When that runs out the drive is marked hung (s->drives[d].hung): it is
 * treated as missing (state_drive_absent) until the call finishes, the call
 * reports EIO, and anything later made of the drive fails at once with EIO.
 *
 * A call that finishes after its caller gave up is put back where that can
 * be done (a file it created is removed, a directory it made is removed, a
 * rename is undone, a file it opened is closed), so that the drive does not
 * disagree with the tables when it comes back; otherwise it is logged.  When
 * the last such call has finished the drive is no longer hung, and what it
 * held up is retried.
 *
 * Each wrapper behaves as the system call it is named after: 0 (or the fd,
 * or the length) on success, -1 with errno set on failure.  With
 * drive_timeout_s 0, or before dcall_init, the call is made in place.
 */

#include <stddef.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>

struct lr_state;

/* Start the pools (no threads until a call is made).  0, or -1 if memory
 * ran out (calls are then made in place). */
int  dcall_init(struct lr_state *s);

/* Stop the pools: idle threads exit; a thread still stuck in a drive is left
 * to finish (and its pool is not freed).  After this, calls are made in
 * place. */
void dcall_done(struct lr_state *s);

int     dc_open(struct lr_state *s, unsigned d, const char *path, int flags,
                mode_t mode);
int     dc_close(struct lr_state *s, unsigned d, int fd);
int     dc_mkdir(struct lr_state *s, unsigned d, const char *path, mode_t mode);
int     dc_rmdir(struct lr_state *s, unsigned d, const char *path);
int     dc_unlink(struct lr_state *s, unsigned d, const char *path);
int     dc_rename(struct lr_state *s, unsigned d, const char *from,
                  const char *to);
int     dc_lstat(struct lr_state *s, unsigned d, const char *path,
                 struct stat *st);
int     dc_fstat(struct lr_state *s, unsigned d, int fd, struct stat *st);
int     dc_chmod(struct lr_state *s, unsigned d, const char *path, mode_t mode);
int     dc_fchmod(struct lr_state *s, unsigned d, int fd, mode_t mode);
int     dc_lchown(struct lr_state *s, unsigned d, const char *path, uid_t uid,
                  gid_t gid);
int     dc_fchown(struct lr_state *s, unsigned d, int fd, uid_t uid, gid_t gid);
int     dc_utimens(struct lr_state *s, unsigned d, const char *path,
                   const struct timespec ts[2]);
int     dc_truncate(struct lr_state *s, unsigned d, const char *path,
                    off_t size);
int     dc_ftruncate(struct lr_state *s, unsigned d, int fd, off_t size);
int     dc_lsetxattr(struct lr_state *s, unsigned d, const char *path,
                     const char *name, const void *value, size_t size,
                     int flags);
int     dc_lremovexattr(struct lr_state *s, unsigned d, const char *path,
                        const char *name);
ssize_t dc_lgetxattr(struct lr_state *s, unsigned d, const char *path,
                     const char *name, void *value, size_t size);
ssize_t dc_llistxattr(struct lr_state *s, unsigned d, const char *path,
                      char *list, size_t size);

/*
 * Read `want` bytes at `offset` of the file at path into buf (block_size
 * bytes, the rest zeroed), as the parity drain does: a block that is all
 * hole is zeros without being read.  0, or -1 when it could not be read in
 * full (errno EIO when the drive timed out).
 */
int     dc_read_block(struct lr_state *s, unsigned d, const char *path,
                      off_t offset, size_t want, void *buf, size_t block_size);

/* 1 if the directory at path holds anything but . and .., 0 if it is
 * empty, -1 if it cannot be read. */
int     dc_dir_has_entries(struct lr_state *s, unsigned d, const char *path);

/*
 * The entries of the directory at path, but . and .., read in full in the
 * drive's pool: *out is a malloc'd buffer of *len bytes holding, for each
 * entry, its d_type as one byte and then its name with the NUL.  The caller
 * frees it.  0, or -1 when the directory cannot be opened or read.
 */
int     dc_list_dir(struct lr_state *s, unsigned d, const char *path,
                    char **out, size_t *len);
int     dc_fsync(struct lr_state *s, unsigned d, int fd);
int     dc_stat(struct lr_state *s, unsigned d, const char *path,
                struct stat *st);
int     dc_statvfs(struct lr_state *s, unsigned d, const char *path,
                   struct statvfs *sv);
ssize_t dc_readlink(struct lr_state *s, unsigned d, const char *path,
                    char *buf, size_t size);
