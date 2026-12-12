#define _GNU_SOURCE          /* O_DIRECT */
#define FUSE_USE_VERSION 35
#include <fuse.h>
#include <fuse_lowlevel.h>   /* fuse_session_exit */

#include "fuse_ops.h"
#include "dcall.h"
#include "state.h"
#include "metadata.h"
#include "journal.h"
#include "parity.h"
#include "ctrl.h"
#include "lock.h"
#include "intent.h"
#include "drive.h"
#include "import.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>
#include <time.h>

/* Per-open-handle state stored in fi->fh.
 * fd == -1 means the real drive is unavailable; reads use parity recovery. */
typedef struct {
    int      fd;    /* real file descriptor, or -1 for dead-drive opens;
                     * a read may set it later (__atomic) once the real file
                     * can be opened again */
    lr_file *file;  /* record this handle refers to; kept alive by open_count.
                     * A pointer rather than a vpath, so the handle follows the
                     * file across renames. */
    int      writer; /* counted in its drive's `writers` */
} lr_fh_t;

/*
 * Flags for open(2) on the real file.  O_APPEND is left out: the kernel has
 * already turned an appending write into a write at an explicit offset, and
 * pwrite on an O_APPEND descriptor ignores its offset and appends instead,
 * which misplaces page-cache writeback of a shared mapping.
 */
static int backing_flags(int flags)
{
    /* O_DIRECT is left out too: reads land in libfuse's reply buffer, which
     * is not aligned as direct I/O needs.  The handle gets direct_io
     * instead, so the kernel still bypasses its page cache. */
    return flags & ~(O_APPEND | O_DIRECT);
}

/* Modes of real files and directories: liveraid must always be able to
 * read and write what it stores (parity reads every file).  The mode the
 * user asked for is kept in the record and reported; the kernel enforces it
 * (default_permissions). */
static mode_t real_file_mode(mode_t mode) { return (mode & 07777) | 0600; }
static mode_t real_dir_mode(mode_t mode)  { return (mode & 07777) | 0700; }

/* Would a real path for vpath (on any drive) be too long? */
static int path_too_long(const lr_state *s, const char *vpath)
{
    size_t longest = 0;
    for (unsigned i = 0; i < s->drive_count; i++) {
        size_t l = strlen(s->drives[i].dir);
        if (l > longest)
            longest = l;
    }
    return strlen(vpath) + longest + 16 >= PATH_MAX;
}

/* Does err say the drive (or the file on it) cannot be reached, so the file
 * is read through parity and reports no extended attributes?  ENOENT: the
 * real file is gone; EIO: unreadable; ENXIO: the drive is missing; the rest
 * are what a drive that went away under a mount (network, FUSE, USB)
 * answers.  Not EACCES or EPERM: those are about the caller. */
static int backing_unavailable(int err)
{
    return err == ENOENT || err == EIO || err == ENXIO || err == ENOTCONN ||
           err == ENODEV || err == ESTALE || err == ENOMEDIUM;
}

/* Is the last name in vpath longer than a name may be?  The backing
 * filesystems refuse such names for files and directories themselves, but
 * a symlink has no real file: without this the mount would hold names no
 * ordinary filesystem accepts (FUSE passes names up to 1024 bytes). */
static int name_too_long(const char *vpath)
{
    const char *slash = strrchr(vpath, '/');
    return strlen(slash ? slash + 1 : vpath) > NAME_MAX;
}

/*
 * libfuse does not pass on the unlink of a file that is still open (or the
 * rename of another file over it): it renames the file to
 * .fuse_hidden%08x%08x and unlinks that name after the last close.  Kept
 * as a rename, the hidden name would be a record like any other: saved in
 * the content file, left behind for good by a crash, and keeping its
 * directory from being removed.  So a rename to such a name is taken as
 * the unlink it stands for (the open handles keep working), unlinking such
 * a name that is not there succeeds, and nothing else may take such a name.
 */
static int is_fuse_hidden(const char *vpath)
{
    const char *slash = strrchr(vpath, '/');
    const char *name  = slash ? slash + 1 : vpath;
    if (strncmp(name, ".fuse_hidden", 12) != 0 || strlen(name) != 28)
        return 0;
    for (const char *c = name + 12; *c; c++)
        if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f')))
            return 0;
    return 1;
}

/* New entries belong to whoever made them.  Only root can give them away;
 * otherwise they belong to liveraid's user, who is the caller or someone
 * the caller was let in by (allow_other). */
static void give_to_caller(lr_state *s, unsigned d, const char *real, int fd,
                           uid_t *uid, gid_t *gid)
{
    if (geteuid() != 0)
        return;
    struct fuse_context *ctx = fuse_get_context();
    int rc = fd >= 0 ? dc_fchown(s, d, fd, ctx->uid, ctx->gid)
                     : dc_lchown(s, d, real, ctx->uid, ctx->gid);
    if (rc == 0) {
        *uid = ctx->uid;
        *gid = ctx->gid;
    }
}

/* A directory's contents changed: its stored mtime (if it has a record)
 * moves on, as a real directory's does.  Not logged: a crash loses at most
 * this. Caller holds state_lock (wrlock). */
static void touch_parent(lr_state *s, const char *vpath)
{
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", vpath);
    char *slash = strrchr(parent, '/');
    if (!slash)
        return;
    if (slash == parent)
        slash[1] = '\0';
    else
        *slash = '\0';
    lr_dir *d = state_find_dir(s, parent);
    if (d) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        d->mtime_sec  = now.tv_sec;
        d->mtime_nsec = now.tv_nsec;
    }
}

/* A file's attributes from its record alone (its real file cannot be
 * seen). */
static void stat_from_record(const lr_file *f, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_mode         = f->mode ? f->mode : (S_IFREG | 0644);
    st->st_nlink        = 1;
    st->st_size         = f->size;
    st->st_blocks       = (blkcnt_t)((f->size + 511) / 512);  /* not sparse */
    st->st_blksize      = 4096;
    st->st_uid          = f->uid;
    st->st_gid          = f->gid;
    st->st_mtim.tv_sec  = f->mtime_sec;
    st->st_mtim.tv_nsec = f->mtime_nsec;
    st->st_atim         = st->st_mtim;
    st->st_ctim         = st->st_mtim;
    st->st_ino          = f->ino;
}

/* A file's attributes: the real file's, with the mode, owner and inode
 * number from the record (the real file's mode may have been widened, see
 * real_file_mode). */
static void stat_with_record(const lr_file *f, struct stat *st)
{
    if (f->mode)
        st->st_mode = (st->st_mode & S_IFMT) | (f->mode & 07777);
    st->st_uid = f->uid;
    st->st_gid = f->gid;
    st->st_ino = f->ino;
}

/*
 * A file record has just been removed from file_table/file_list.  Free it,
 * or if handles are still open, leave it for the last release to free.
 * Caller holds state_lock for writing.
 */
static void file_retire(lr_file *f)
{
    if (f->open_count > 0)
        f->unlinked = 1;
    else
        lr_file_free(f);
}

/* Drop one open-handle reference.  Caller holds state_lock for writing. */
static void file_put(lr_file *f)
{
    if (f->open_count > 0)
        f->open_count--;
    if (f->open_count == 0 && f->unlinked)
        lr_file_free(f);
}

/*
 * Remove a file from the namespace: take it out of the tables, give back its
 * parity positions (marked dirty so parity is recomputed without the file)
 * and retire the record.  The real file is left for the caller to deal with.
 * Caller holds state_lock for writing; f must not be used afterwards.
 */
static void file_drop(lr_state *s, lr_file *f)
{
    unsigned drive_idx = f->drive_idx;

    state_unlink_file(s, f);
    if (f->block_count > 0) {
        if (s->journal)
            journal_mark_dirty_range(s->journal, drive_idx,
                                     f->parity_pos_start, f->block_count);
        free_positions(&s->drives[drive_idx].pos_alloc,
                       f->parity_pos_start, f->block_count);
    }
    state_index_remove(s, f);
    file_retire(f);
}

/* Is path a strict ancestor directory of vpath? */
static int path_is_under(const char *vpath, const char *dir, size_t dir_len)
{
    return strncmp(vpath, dir, dir_len) == 0 && vpath[dir_len] == '/';
}

/*
 * Does the directory hold anything the content file knows about: a file, a
 * symlink, or an explicit subdirectory?  The backing directories cannot
 * answer this on their own: symlinks have no real file, and entries on a
 * missing drive are not visible.  Caller holds state_lock.
 */
static int dir_has_entries(lr_state *s, const char *path)
{
    /* The directory index answers at once; the lists are walked only when
     * it could not be kept (memory ran out). */
    int below = state_dir_below(s, path);
    if (below >= 0)
        return below;

    size_t len = strlen(path);
    lr_list_node *node;

    for (node = lr_list_head(&s->file_list); node; node = node->next)
        if (path_is_under(((lr_file *)node->data)->vpath, path, len))
            return 1;
    for (node = lr_list_head(&s->symlink_list); node; node = node->next)
        if (path_is_under(((lr_symlink *)node->data)->vpath, path, len))
            return 1;
    for (node = lr_list_head(&s->dir_list); node; node = node->next)
        if (path_is_under(((lr_dir *)node->data)->vpath, path, len))
            return 1;
    return 0;
}

/*
 * Resolve the mtime argument of utimens for entries whose time is kept only
 * in memory: UTIME_NOW means the current time, UTIME_OMIT means leave as is.
 */
static void set_mtime(time_t *sec, long *nsec, const struct timespec *mtime)
{
    if (mtime->tv_nsec == UTIME_OMIT)
        return;
    struct timespec ts = *mtime;
    if (ts.tv_nsec == UTIME_NOW)
        clock_gettime(CLOCK_REALTIME, &ts);
    *sec  = ts.tv_sec;
    *nsec = ts.tv_nsec;
}

/*
 * Clear setuid, and setgid on a group-executable file, after its content
 * changed, as a local filesystem does. lr_init tells the kernel that the
 * filesystem does this itself (FUSE_CAP_HANDLE_KILLPRIV_V2). The bits survive
 * only when the caller and this process are both root, standing in for
 * CAP_FSETID. security.capability needs nothing here: the underlying
 * filesystem drops it whenever the real file is written or truncated.
 * fd < 0 means change the mode by path. Caller holds state_lock (wrlock).
 */
static void drop_suid_sgid(lr_file *f, int fd)
{
    mode_t kill = f->mode & S_ISUID;
    if ((f->mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP))
        kill |= S_ISGID;
    if (!kill)
        return;
    if (fuse_get_context()->uid == 0 && geteuid() == 0)
        return;

    /* The chmod fails when this process does not own the file; the write or
     * truncate it just did has then cleared the bits already. Either way the
     * stored mode follows the real file. */
    mode_t perms = (f->mode & ~kill) & 07777;
    struct stat st;
    lr_state *s = g_state;
    unsigned  d = f->drive_idx;
    int rc = fd >= 0 ? dc_fchmod(s, d, fd, real_file_mode(perms))
                     : dc_chmod(s, d, f->real_path, real_file_mode(perms));
    if (rc != 0 && (fd >= 0 ? dc_fstat(s, d, fd, &st)
                            : dc_lstat(s, d, f->real_path, &st)) == 0)
        perms = (perms & ~(mode_t)(S_ISUID | S_ISGID)) |
                (st.st_mode & (S_ISUID | S_ISGID));
    f->mode = (f->mode & ~(mode_t)07777) | perms;
}

/*
 * The real file was just truncated to nothing by an open with O_TRUNC:
 * release its parity positions and treat it as a truncate.
 * Caller holds state_lock (wrlock).
 */
static void file_emptied(lr_state *s, lr_file *f, int fd)
{
    if (f->block_count > 0) {
        if (s->journal)
            journal_mark_dirty_range(s->journal, f->drive_idx,
                                     f->parity_pos_start, f->block_count);
        free_positions(&s->drives[f->drive_idx].pos_alloc,
                       f->parity_pos_start, f->block_count);
        uint32_t old_start = f->parity_pos_start, old_count = f->block_count;
        f->block_count      = 0;
        f->parity_pos_start = 0;    /* meaningless with no blocks */
        state_index_update(s, f, old_start, old_count);
    }
    f->size = 0;
    f->change_seq++;
    drop_suid_sgid(f, fd);
    struct stat st;
    if (dc_fstat(s, f->drive_idx, fd, &st) == 0) {
        f->mtime_sec  = st.st_mtim.tv_sec;
        f->mtime_nsec = st.st_mtim.tv_nsec;
    }
    intent_log_file(s, f);
}

/*--------------------------------------------------------------------
 * Helper: build the real path for vpath on a given drive.
 * Works for both files and directories; vpath may be "/".
 * Caller must hold state_lock (at minimum rdlock) before calling.
 *------------------------------------------------------------------*/
static void real_path_on_drive(lr_state *s, unsigned drive_idx,
                                const char *vpath,
                                char *real, size_t real_sz)
{
    const char *rel = vpath[0] == '/' ? vpath + 1 : vpath;
    int n = snprintf(real, real_sz, "%s%s", s->drives[drive_idx].dir, rel);
    /* Cut short, the path would name some other file or directory (an
     * ancestor, or a shorter name): an empty path names none, so every
     * call on it fails with ENOENT, as for a drive that does not have it. */
    if (n < 0 || (size_t)n >= real_sz)
        real[0] = '\0';
}

/*--------------------------------------------------------------------
 * Helper: is vpath a directory?  The root; a directory record (it stands
 * on its own: the directory exists even when its only backing directory was
 * on a drive that is gone); a directory that records lie below (files,
 * symlinks, recorded directories); or a directory on a data drive that is
 * present (covers empty directories).
 * Caller must hold state_lock.
 *------------------------------------------------------------------*/
static int is_any_dir(lr_state *s, const char *vpath)
{
    if (strcmp(vpath, "/") == 0)
        return 1;
    if (state_find_dir(s, vpath) || dir_has_entries(s, vpath))
        return 1;
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        if (state_drive_absent(s, i))
            continue;
        real_path_on_drive(s, i, vpath, real, sizeof(real));
        struct stat st;
        if (dc_lstat(s, i, real, &st) == 0 && S_ISDIR(st.st_mode))
            return 1;
    }
    return 0;
}

/* A directory with nothing on the drives to say what it is: owned by the
 * daemon's user, as the root is (the kernel checks permissions against what
 * is reported, default_permissions). */
static void stat_virtual_dir(struct stat *st)
{
    st->st_mode  = S_IFDIR | 0755;
    st->st_nlink = 2;
    st->st_uid   = getuid();
    st->st_gid   = getgid();
}

/*--------------------------------------------------------------------
 * Helper: a directory at path has just been removed or moved away.  On a
 * drive that is missing or hung its backing directory may still be there:
 * it goes when the drive is back (drive_sweep_gone) rather than coming back
 * with it.  Caller holds state_lock (wrlock).
 *------------------------------------------------------------------*/
static void dir_gone_from_absent(lr_state *s, const char *path)
{
    for (unsigned i = 0; i < s->drive_count; i++) {
        if (!state_drive_absent(s, i))
            continue;
        if (state_add_gone(s, path, i) != 0) {
            fprintf(stderr, "liveraid: out of memory: %s may come back when "
                            "drive '%s' is back\n", path, s->drives[i].name);
            continue;
        }
        intent_log_gone(s, path, i);
    }
}

/*--------------------------------------------------------------------
 * Helper: find or create a dir_table entry for path, seeding metadata
 * from the first real backing directory when creating a new entry.
 * Caller must hold state_lock (wrlock).
 *------------------------------------------------------------------*/
static lr_dir *dir_get_or_create(lr_state *s, const char *path)
{
    lr_dir *d = state_find_dir(s, path);
    if (d)
        return d;

    d = lr_dir_new(path);
    if (!d)
        return NULL;

    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        if (state_drive_absent(s, i))
            continue;
        real_path_on_drive(s, i, path, real, sizeof(real));
        struct stat st;
        if (dc_lstat(s, i, real, &st) == 0 && S_ISDIR(st.st_mode)) {
            d->mode       = st.st_mode;
            d->uid        = st.st_uid;
            d->gid        = st.st_gid;
            d->mtime_sec  = st.st_mtim.tv_sec;
            d->mtime_nsec = st.st_mtim.tv_nsec;
            break;
        }
    }
    if (!d->mode) {
        /* Nothing on the drives: as getattr reported it (stat_virtual_dir). */
        struct stat vst;
        stat_virtual_dir(&vst);
        d->mode = vst.st_mode;
        d->uid  = vst.st_uid;
        d->gid  = vst.st_gid;
    }

    state_insert_dir(s, d);
    return d;
}

/*--------------------------------------------------------------------
 * Helper: copy every extended attribute of directory src to directory dst.
 * Best effort: an attribute that cannot be read or written is skipped.
 *------------------------------------------------------------------*/
static void copy_dir_xattrs(lr_state *s, unsigned sd, const char *src,
                            unsigned dd, const char *dst)
{
    ssize_t len = dc_llistxattr(s, sd, src, NULL, 0);
    if (len <= 0)
        return;
    char *names = malloc((size_t)len);
    if (!names)
        return;
    len = dc_llistxattr(s, sd, src, names, (size_t)len);

    for (char *n = names; len > 0 && n < names + len; n += strlen(n) + 1) {
        ssize_t vlen = dc_lgetxattr(s, sd, src, n, NULL, 0);
        if (vlen < 0)
            continue;
        char *val = malloc(vlen ? (size_t)vlen : 1);
        if (!val)
            break;
        vlen = dc_lgetxattr(s, sd, src, n, val, (size_t)vlen);
        if (vlen >= 0)
            dc_lsetxattr(s, dd, dst, n, val, (size_t)vlen, 0);
        free(val);
    }
    free(names);
}

/*--------------------------------------------------------------------
 * Helper: create the directory real_dir on drive_idx if it is missing,
 * taking its mode and extended attributes from the same directory on
 * another drive when one exists (mode 0755 otherwise).
 * Caller must hold state_lock (at least rdlock).
 *------------------------------------------------------------------*/
/* Make one backing directory (its parent exists).  0, or the errno of a
 * mkdir that failed for another reason than the directory being there. */
static int make_backing_dir(lr_state *s, unsigned drive_idx,
                            const char *real_dir)
{
    struct stat st;
    if (dc_lstat(s, drive_idx, real_dir, &st) == 0)
        return 0;

    /* Virtual path = '/' + the part after the drive directory */
    char vpath[PATH_MAX];
    snprintf(vpath, sizeof(vpath), "/%s",
             real_dir + strlen(s->drives[drive_idx].dir));

    /* mkdir(2) drops setuid/setgid and takes the creator as owner: set
     * owner, then mode (chown can clear setgid), from the directory's record
     * or, failing that, its copy on another drive. */
    lr_dir *rec = state_find_dir(s, vpath);
    for (unsigned i = 0; i < s->drive_count; i++) {
        if (i == drive_idx || state_drive_absent(s, i))
            continue;
        char other[PATH_MAX];
        real_path_on_drive(s, i, vpath, other, sizeof(other));
        if (dc_lstat(s, i, other, &st) == 0 && S_ISDIR(st.st_mode)) {
            mode_t mode = rec ? rec->mode : st.st_mode;
            if (dc_mkdir(s, drive_idx, real_dir, real_dir_mode(mode)) != 0)
                return errno == EEXIST ? 0 : errno;
            if (dc_lchown(s, drive_idx, real_dir, rec ? rec->uid : st.st_uid,
                          rec ? rec->gid : st.st_gid) != 0) { /* best effort */ }
            dc_chmod(s, drive_idx, real_dir, real_dir_mode(mode));
            copy_dir_xattrs(s, i, other, drive_idx, real_dir);
            return 0;
        }
    }
    if (dc_mkdir(s, drive_idx, real_dir, real_dir_mode(rec ? rec->mode : 0755)) != 0)
        return errno == EEXIST ? 0 : errno;
    if (rec) {
        if (dc_lchown(s, drive_idx, real_dir, rec->uid, rec->gid) != 0) { /* best effort */ }
        dc_chmod(s, drive_idx, real_dir, real_dir_mode(rec->mode));
    }
    return 0;
}

/*--------------------------------------------------------------------
 * Helper: create parent directories for real_file_path on drive_idx,
 * each one modelled on the same directory on another drive
 * (see make_backing_dir).
 *
 * Caller must hold state_lock (at least rdlock).
 *------------------------------------------------------------------*/
/* Make the backing directories above real_file_path on a drive.  0, or
 * the errno of the first that could not be made (ENOSPC, EROFS, ...), which
 * the caller reports instead of the ENOENT the next call would get. */
static int mkdirs_p(lr_state *s, unsigned drive_idx,
                    const char *real_file_path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", real_file_path);

    size_t drive_dir_len = strlen(s->drives[drive_idx].dir);  /* ends in '/' */

    /* The drive directory itself is never created: if it is missing, the
     * drive's disk is not mounted, and a directory made there would take
     * its place on the filesystem underneath. */
    char *slash = strrchr(tmp, '/');
    if (!slash || (size_t)(slash - tmp) < drive_dir_len)
        return 0;
    *slash = '\0'; /* tmp is now the parent directory real path */

    /* Usually it is there already: one call instead of one per component. */
    struct stat st;
    if (dc_lstat(s, drive_idx, tmp, &st) == 0)
        return 0;

    /* Walk from left, creating each missing component */
    for (char *p = tmp + drive_dir_len; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        int err = make_backing_dir(s, drive_idx, tmp);
        *p = '/';
        if (err)
            return err;
    }

    /* Final (leaf) directory */
    return make_backing_dir(s, drive_idx, tmp);
}

/*--------------------------------------------------------------------
 * getattr
 *
 * What the records say is read under state_lock, and every call into a
 * drive (fstat, lstat, the probes for a backing directory) is made after
 * it is released: a drive that hangs then holds up the lookups that need
 * it, not every thread that wants the lock.
 *------------------------------------------------------------------*/

/* The first backing directory of path on a drive that is present: 1 and
 * its attributes in *st (if st is not NULL), or 0.  Needs no lock: the
 * drives' directories do not change while the array is mounted. */
static int backing_dir_stat(lr_state *s, const char *path, struct stat *st)
{
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        struct stat real_st;
        if (state_drive_absent(s, i))
            continue;
        real_path_on_drive(s, i, path, real, sizeof(real));
        if (dc_lstat(s, i, real, &real_st) == 0 && S_ISDIR(real_st.st_mode)) {
            if (st) {
                *st = real_st;
                st->st_nlink = 2;
            }
            return 1;
        }
    }
    return 0;
}

/* A copy of a file record's attributes, for use after state_lock is let
 * go: its paths are not copied (they may be freed by then). */
static lr_file record_attrs(const lr_file *f)
{
    lr_file c = *f;
    c.vpath = c.real_path = NULL;
    return c;
}

static int lr_getattr(const char *path, struct stat *st,
                      struct fuse_file_info *fi)
{
    lr_state *s = g_state;

    memset(st, 0, sizeof(*st));

    /* An open file: answer for the handle, not the name, which another
     * process may have just renamed something over. */
    if (fi && fi->fh) {
        lr_fh_t *fh = (lr_fh_t *)(uintptr_t)fi->fh;
        int fd = __atomic_load_n(&fh->fd, __ATOMIC_ACQUIRE);
        pthread_rwlock_rdlock(&s->state_lock);
        lr_file rec = record_attrs(fh->file);
        pthread_rwlock_unlock(&s->state_lock);
        if (fd >= 0 && fstat(fd, st) == 0) {
            stat_with_record(&rec, st);
        } else {
            memset(st, 0, sizeof(*st));
            stat_from_record(&rec, st);
        }
        return 0;
    }

    /* A handle libfuse could not find a name for (its directory was
     * removed while it was open) comes with neither. */
    if (!path)
        return -ESTALE;

    /* Root directory: the first drive's root, if one is there. */
    if (strcmp(path, "/") == 0) {
        if (!backing_dir_stat(s, "/", st))
            stat_virtual_dir(st);
        st->st_ino = LR_INO_ROOT;
        return 0;
    }

    pthread_rwlock_rdlock(&s->state_lock);

    /* Real file? */
    lr_file *f = state_find_file(s, path);
    if (f) {
        lr_file  rec  = record_attrs(f);
        unsigned d    = f->drive_idx;
        char    *real = state_drive_absent(s, d) ? NULL : strdup(f->real_path);
        pthread_rwlock_unlock(&s->state_lock);
        struct stat real_st;
        if (real && dc_lstat(s, d, real, &real_st) == 0) {
            *st = real_st;
            stat_with_record(&rec, st);
        } else {
            /* File in table but not on disk: use stored metadata */
            stat_from_record(&rec, st);
        }
        free(real);
        return 0;
    }

    /* Symlink? */
    lr_symlink *sl = state_find_symlink(s, path);
    if (sl) {
        st->st_mode         = S_IFLNK | 0777;
        st->st_nlink        = 1;
        st->st_size         = (off_t)strlen(sl->target);
        st->st_uid          = sl->uid;
        st->st_gid          = sl->gid;
        st->st_mtim.tv_sec  = sl->mtime_sec;
        st->st_mtim.tv_nsec = sl->mtime_nsec;
        st->st_atim         = st->st_mtim;   /* only mtime is stored */
        st->st_ctim         = st->st_mtim;
        st->st_blksize      = 4096;
        st->st_ino          = sl->ino;
        pthread_rwlock_unlock(&s->state_lock);
        return 0;
    }

    /* Directory?  A record is authoritative, then a backing directory, then
     * records below (the same test as is_any_dir, each step once). */
    lr_dir *d = state_find_dir(s, path);
    if (d) {
        st->st_mode        = S_IFDIR | (d->mode & 07777);
        st->st_nlink       = 2;
        st->st_uid         = d->uid;
        st->st_gid         = d->gid;
        st->st_mtim.tv_sec  = d->mtime_sec;
        st->st_mtim.tv_nsec = d->mtime_nsec;
        st->st_atim        = st->st_mtim;
        st->st_ctim        = st->st_mtim;
        st->st_blksize     = 4096;
        st->st_ino         = d->ino;
        pthread_rwlock_unlock(&s->state_lock);
        return 0;
    }
    int virt = dir_has_entries(s, path);
    pthread_rwlock_unlock(&s->state_lock);

    if (backing_dir_stat(s, path, st)) {
        st->st_ino = state_implicit_ino(path);
        return 0;
    }
    if (virt) {
        stat_virtual_dir(st);
        st->st_ino = state_implicit_ino(path);
        return 0;
    }
    return -ENOENT;
}

/*--------------------------------------------------------------------
 * readdir
 *
 * The names are gathered under state_lock (from the directory index, or
 * from one walk of the record lists if it could not be kept), with the
 * attributes the records give; real files are lstat'ed, and the names
 * handed to the kernel, after it is released.  A set of the names gathered
 * keeps every name to one entry.
 *------------------------------------------------------------------*/
typedef struct {
    lr_hash_node node;      /* in rd_list.names */
    char        *real;      /* readdir-plus: a file on a present drive */
    unsigned     drive;     /* that drive */
    mode_t       rec_mode;  /* that file's recorded mode (0: the real one) */
    struct stat  st;        /* readdir-plus: attributes from the record */
    int          have_st;
    uint64_t     ino;       /* its inode number (see LR_INO_ROOT) */
    mode_t       type;      /* S_IFREG, S_IFLNK or S_IFDIR */
    char         name[];
} rd_entry;

typedef struct {
    lr_state   *s;
    const char *path;       /* the directory being listed */
    int         plus;
    lr_hash     names;      /* name -> rd_entry */
    rd_entry  **v;
    size_t      n, cap;
    int         oom;        /* a name could not be kept: the listing would
                             * be incomplete, so the call fails */
} rd_list;

static int rd_name_cmp(const void *arg, const void *obj)
{
    return strcmp((const char *)arg, ((const rd_entry *)obj)->name) != 0;
}

/* Add name unless it is there already; the new entry, or NULL. */
static rd_entry *rd_add_name(rd_list *l, const char *name)
{
    uint32_t h = lr_hash_string(name);
    if (lr_hash_search(&l->names, h, rd_name_cmp, name))
        return NULL;
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 64;
        rd_entry **v = realloc(l->v, nc * sizeof(*v));
        if (!v) {
            l->oom = 1;
            return NULL;
        }
        l->v = v;
        l->cap = nc;
    }
    size_t nl = strlen(name);
    rd_entry *e = calloc(1, sizeof(*e) + nl + 1);
    if (!e) {
        l->oom = 1;
        return NULL;
    }
    memcpy(e->name, name, nl + 1);
    lr_hash_insert(&l->names, &e->node, e, h);
    l->v[l->n++] = e;
    return e;
}

/* A child that records lie at or below.  Caller holds state_lock. */
static int rd_add_child(const char *name, void *arg)
{
    rd_list  *l = (rd_list *)arg;
    rd_entry *e = rd_add_name(l, name);
    if (!e)
        return l->oom;

    char child[PATH_MAX];
    int  n = snprintf(child, sizeof(child), "%s/%s",
                      strcmp(l->path, "/") ? l->path : "", name);
    if (n < 0 || (size_t)n >= sizeof(child))
        return 0;
    lr_state *s = l->s;
    lr_file  *f = state_find_file(s, child);
    if (f) {
        e->ino  = f->ino;
        e->type = S_IFREG;
        if (!l->plus)
            return 0;
        stat_from_record(f, &e->st);
        e->have_st  = 1;
        e->rec_mode = f->mode;
        e->drive    = f->drive_idx;
        if (!state_drive_absent(s, f->drive_idx) &&
            !(e->real = strdup(f->real_path))) {
            l->oom = 1;
            return 1;
        }
        return 0;
    }
    lr_symlink *sl = state_find_symlink(s, child);
    if (sl) {
        e->ino  = sl->ino;
        e->type = S_IFLNK;
        if (!l->plus)
            return 0;
        e->st.st_mode         = S_IFLNK | 0777;
        e->st.st_nlink        = 1;
        e->st.st_size         = (off_t)strlen(sl->target);
        e->st.st_uid          = sl->uid;
        e->st.st_gid          = sl->gid;
        e->st.st_mtim.tv_sec  = sl->mtime_sec;
        e->st.st_mtim.tv_nsec = sl->mtime_nsec;
        e->st.st_atim         = e->st.st_mtim;
        e->st.st_ctim         = e->st.st_mtim;
        e->st.st_blksize      = 4096;
        e->st.st_ino          = sl->ino;
        e->have_st = 1;
        return 0;
    }
    e->type = S_IFDIR;
    lr_dir *dd = state_find_dir(s, child);
    if (!dd) {
        /* A directory that only has records below it: no attributes here
         * (the kernel asks for them). */
        e->ino = state_implicit_ino(child);
        return 0;
    }
    e->ino = dd->ino;
    if (l->plus) {
        e->st.st_mode         = S_IFDIR | (dd->mode & 07777);
        e->st.st_nlink        = 2;
        e->st.st_uid          = dd->uid;
        e->st.st_gid          = dd->gid;
        e->st.st_mtim.tv_sec  = dd->mtime_sec;
        e->st.st_mtim.tv_nsec = dd->mtime_nsec;
        e->st.st_atim         = e->st.st_mtim;
        e->st.st_ctim         = e->st.st_mtim;
        e->st.st_blksize      = 4096;
        e->st.st_ino          = dd->ino;
        e->have_st = 1;
    }
    return 0;
}

/* Hand an entry to the kernel with its inode number and type only: no
 * attributes (the kernel asks for them when it needs them). */
static void rd_fill_bare(void *buf, fuse_fill_dir_t filler, const char *name,
                         uint64_t ino, mode_t type)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_ino  = ino;
    st.st_mode = type;
    filler(buf, name, &st, 0, 0);
}

/* Without the directory index: the first component below path of every
 * record.  Caller holds state_lock. */
static void rd_scan_lists(rd_list *l)
{
    lr_state *s = l->s;
    size_t plen = strlen(l->path);
    int    root = strcmp(l->path, "/") == 0;
    for (int which = 0; which < 3 && !l->oom; which++) {
        lr_list_node *node = lr_list_head(which == 0 ? &s->file_list :
                                          which == 1 ? &s->symlink_list :
                                                       &s->dir_list);
        for (; node && !l->oom; node = node->next) {
            const char *vp = which == 0 ? ((lr_file *)node->data)->vpath :
                             which == 1 ? ((lr_symlink *)node->data)->vpath :
                                          ((lr_dir *)node->data)->vpath;
            const char *rest;
            if (root)
                rest = vp[0] == '/' ? vp + 1 : NULL;
            else
                rest = path_is_under(vp, l->path, plen) ? vp + plen + 1 : NULL;
            if (!rest || !rest[0])
                continue;
            char   name[NAME_MAX + 1];
            size_t n = strcspn(rest, "/");
            if (n == 0 || n >= sizeof(name))
                continue;
            memcpy(name, rest, n);
            name[n] = '\0';
            rd_add_child(name, l);
        }
    }
}

static int lr_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                      off_t offset, struct fuse_file_info *fi,
                      enum fuse_readdir_flags flags)
{
    (void)offset; (void)fi;
    lr_state *s = g_state;

    filler(buf, ".",  NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    rd_list l;
    memset(&l, 0, sizeof(l));
    l.s    = s;
    l.path = path;
    l.plus = (flags & FUSE_READDIR_PLUS) != 0;
    lr_hash_init(&l.names);
    if (!l.names.buckets)
        return -ENOMEM;

    pthread_rwlock_rdlock(&s->state_lock);
    if (state_dir_children(s, path, rd_add_child, &l) < 0)
        rd_scan_lists(&l);
    unsigned drive_count = s->drive_count;
    pthread_rwlock_unlock(&s->state_lock);

    for (size_t i = 0; i < l.n && !l.oom; i++) {
        rd_entry *e = l.v[i];
        if (!(l.plus && e->have_st)) {
            rd_fill_bare(buf, filler, e->name, e->ino, e->type);
            continue;
        }
        struct stat st = e->st;
        struct stat real_st;
        if (e->real && dc_lstat(s, e->drive, e->real, &real_st) == 0) {
            /* the real file's, with the mode and owner from the record */
            if (e->rec_mode)
                real_st.st_mode = (real_st.st_mode & S_IFMT) |
                                  (e->rec_mode & 07777);
            real_st.st_uid = st.st_uid;
            real_st.st_gid = st.st_gid;
            real_st.st_ino = st.st_ino;
            st = real_st;
        }
        filler(buf, e->name, &st, 0, FUSE_FILL_DIR_PLUS);
    }

    /* Also scan real drive directories for subdirs no record accounts for
     * (e.g. empty directories created on a drive).  Files are the
     * records'. */
    for (unsigned i = 0; i < drive_count && !l.oom; i++) {
        char real[PATH_MAX];
        if (state_drive_absent(s, i))
            continue;       /* what is there is not the drive's */
        pthread_rwlock_rdlock(&s->state_lock);
        real_path_on_drive(s, i, path, real, sizeof(real));
        pthread_rwlock_unlock(&s->state_lock);

        /* The listing goes on without a drive whose directory cannot be
         * read (the records, and the other drives, still answer), but not
         * silently: directories only that drive holds are missing from it.
         * It is read whole in the drive's pool, so a drive that hangs
         * holds the listing up for drive_timeout at most. */
        char  *names = NULL;
        size_t len   = 0;
        if (dc_list_dir(s, i, real, &names, &len) != 0) {
            if (errno != ENOENT && errno != ENOTDIR)
                fprintf(stderr, "liveraid: listing %s: cannot read it on drive "
                                "'%s': %s; directories only that drive holds "
                                "are not listed\n", path, s->drives[i].name,
                        strerror(errno));
            continue;
        }
        for (size_t off = 0; off < len && !l.oom; ) {
            unsigned char type = (unsigned char)names[off];
            const char   *name = names + off + 1;
            off += strlen(name) + 2;
            if (type != DT_DIR && type != DT_UNKNOWN)
                continue;
            if (lr_hash_search(&l.names, lr_hash_string(name), rd_name_cmp,
                               name))
                continue;
            char sub[PATH_MAX + 256];
            snprintf(sub, sizeof(sub), "%s/%s", real, name);
            struct stat st;
            int have_stat = 0;
            if (type == DT_UNKNOWN || l.plus) {
                have_stat = (dc_lstat(s, i, sub, &st) == 0);
                if (type == DT_UNKNOWN && (!have_stat || !S_ISDIR(st.st_mode)))
                    continue;
            }
            if (!rd_add_name(&l, name))
                continue;
            /* No record: the number comes from the path (see LR_INO_ROOT). */
            char child[PATH_MAX];
            snprintf(child, sizeof(child), "%s/%s",
                     strcmp(path, "/") ? path : "", name);
            uint64_t ino = state_implicit_ino(child);
            if (l.plus && have_stat) {
                st.st_ino = ino;
                filler(buf, name, &st, 0, FUSE_FILL_DIR_PLUS);
            } else {
                rd_fill_bare(buf, filler, name, ino, S_IFDIR);
            }
        }
        free(names);
    }

    for (size_t i = 0; i < l.n; i++) {
        free(l.v[i]->real);
        free(l.v[i]);
    }
    free(l.v);
    lr_hash_done(&l.names);
    return l.oom ? -ENOMEM : 0;
}

/*--------------------------------------------------------------------
 * open / release
 *------------------------------------------------------------------*/
static int lr_open(const char *path, struct fuse_file_info *fi)
{
    lr_state *s = g_state;

    lr_fh_t *fh = calloc(1, sizeof(lr_fh_t));
    if (!fh)
        return -ENOMEM;

    /* Increment open_count before releasing the lock so the live-rebuild
     * thread never sees open_count == 0 while we are mid-open.
     * Use wrlock because open_count is a write. */
    if (fi->flags & O_DIRECT)
        fi->direct_io = 1;

    pthread_rwlock_wrlock(&s->state_lock);
    lr_file *f = state_find_file(s, path);
    if (!f) {
        pthread_rwlock_unlock(&s->state_lock);
        free(fh);
        /* The name was found a moment ago: it has just been renamed over or
         * removed.  ESTALE makes the kernel look it up again rather than
         * report a file that exists as missing. */
        return -ESTALE;
    }
    char real[PATH_MAX];
    snprintf(real, sizeof(real), "%s", f->real_path);
    int has_parity = (s->parity != NULL && s->parity->levels > 0);
    int writing    = (fi->flags & O_ACCMODE) != O_RDONLY;
    if (writing && state_drive_absent(s, f->drive_idx)) {
        /* Nothing on a missing drive can be changed until it is back or
         * rebuilt. */
        pthread_rwlock_unlock(&s->state_lock);
        free(fh);
        return -EROFS;
    }
    f->open_count++;
    f->change_seq++;
    fh->file   = f;
    fh->writer = writing;
    if (writing)
        s->drives[f->drive_idx].writers++;

    int fd, saved;
    if (state_drive_absent(s, f->drive_idx)) {
        /* Whatever is at the real path is not the drive's (its disk is
         * not mounted there). */
        pthread_rwlock_unlock(&s->state_lock);
        fd    = -1;
        saved = ENXIO;
    } else if (fi->flags & O_TRUNC) {
        /* The kernel passes O_TRUNC through, so this open empties the real
         * file; bring size and parity positions in line under the same lock. */
        fd = dc_open(s, f->drive_idx, real, backing_flags(fi->flags) & ~O_CREAT, 0);
        saved = errno;
        if (fd >= 0)
            file_emptied(s, f, fd);
        pthread_rwlock_unlock(&s->state_lock);
    } else {
        /* Opened after the lock is let go: libfuse holds this path, and
         * every directory above it, against renames and unlinks until the
         * open is answered (its tree lock), so the real path still names
         * f's file.  Through the drive's pool too: on a drive that hangs, a
         * read-only open then gives up (EIO) and reads through parity. */
        unsigned d = f->drive_idx;
        pthread_rwlock_unlock(&s->state_lock);
        fd = dc_open(s, d, real, backing_flags(fi->flags) & ~O_CREAT, 0);
        saved = errno;
    }
    if (fd >= 0) {
        fh->fd = fd;
        fi->fh = (uint64_t)(uintptr_t)fh;
        return 0;
    }

    /* Open failed.  For read-only opens, allow recovery via parity. */
    if ((fi->flags & O_ACCMODE) == O_RDONLY && backing_unavailable(saved) &&
        has_parity) {
        fh->fd = -1;
        fi->fh = (uint64_t)(uintptr_t)fh;
        return 0;
    }

    /* Open failed with no recovery path — undo the open_count increment. */
    pthread_rwlock_wrlock(&s->state_lock);
    if (fh->writer)
        s->drives[f->drive_idx].writers--;
    file_put(f);
    pthread_rwlock_unlock(&s->state_lock);
    free(fh);
    return -saved;
}

static int lr_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    lr_fh_t  *fh = (lr_fh_t *)(uintptr_t)fi->fh;
    lr_state *s  = g_state;

    pthread_rwlock_wrlock(&s->state_lock);
    lr_file *f = fh->file;
    if (fh->writer)
        s->drives[f->drive_idx].writers--;
    /* Writes log a file only when its positions change; the size they
     * leave behind is recorded here at the latest, and so is the mtime
     * they gave it (what getattr reports, and rebuild restores, when the
     * real file cannot be seen). */
    if ((fi->flags & O_ACCMODE) != O_RDONLY && !f->unlinked) {
        struct stat st;
        if (fh->fd >= 0 && dc_fstat(s, f->drive_idx, fh->fd, &st) == 0) {
            f->mtime_sec  = st.st_mtim.tv_sec;
            f->mtime_nsec = st.st_mtim.tv_nsec;
        }
        intent_log_file(s, f);
    }
    file_put(f);
    pthread_rwlock_unlock(&s->state_lock);

    if (fh->fd >= 0)
        close(fh->fd);
    free(fh);
    return 0;
}

/*
 * The handle's descriptor.  A handle opened while its real file could not be
 * (fd -1: the drive was missing, or the file gone) tries again: once the
 * drive is back or the file rebuilt it reads the file rather than decode,
 * which fails wherever parity is being brought up to date.  Only read-only
 * handles are ever left without a descriptor.
 */
static int handle_fd(lr_state *s, lr_fh_t *fh)
{
    int fd = __atomic_load_n(&fh->fd, __ATOMIC_ACQUIRE);
    if (fd >= 0)
        return fd;
    char real[PATH_MAX] = "";
    pthread_rwlock_rdlock(&s->state_lock);
    unsigned d = fh->file->drive_idx;
    if (!fh->file->unlinked && !state_drive_absent(s, d))
        snprintf(real, sizeof(real), "%s", fh->file->real_path);
    pthread_rwlock_unlock(&s->state_lock);
    int nfd = real[0] ? dc_open(s, d, real, O_RDONLY | O_CLOEXEC, 0) : -1;
    if (nfd < 0)
        return -1;
    int expected = -1;
    if (__atomic_compare_exchange_n(&fh->fd, &expected, nfd, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return nfd;
    close(nfd);
    return expected;
}

/*--------------------------------------------------------------------
 * read / write
 *------------------------------------------------------------------*/
/*
 * Reconstruct [offset, offset+size) of the file from parity.  Returns the
 * number of bytes produced (short only at the file's recorded end) or a
 * negative errno.  Takes write_lock exclusively, then state_lock for reading:
 * a write to another drive's file at the same position must not land between
 * the check that parity is current and the reads that decode with it.
 */
static int recover_range(lr_state *s, lr_file *f, char *buf, size_t size,
                         off_t offset)
{
    pthread_rwlock_wrlock(&s->write_lock);
    pthread_rwlock_rdlock(&s->state_lock);

    int rc;

    /* An unlinked file has given up its parity positions: nothing to recover from. */
    if (f->unlinked || !s->parity || s->parity->levels == 0) {
        rc = -EIO;
        goto out;
    }

    uint32_t bs          = s->cfg.block_size;
    unsigned drive_idx   = f->drive_idx;
    uint32_t pos_start   = f->parity_pos_start;
    uint32_t block_count = f->block_count;
    int64_t  file_size   = f->size;

    if ((int64_t)offset >= file_size) {
        rc = 0;
        goto out;
    }
    if ((int64_t)(offset + (off_t)size) > file_size)
        size = (size_t)(file_size - offset);

    uint32_t first_blk = (uint32_t)(offset / bs);
    uint32_t last_blk  = (uint32_t)((offset + (off_t)size - 1) / bs);

    void *tmp = malloc(bs);
    if (!tmp) {
        rc = -ENOMEM;
        goto out;
    }

    ssize_t total = 0;
    for (uint32_t blk = first_blk; blk <= last_blk; blk++) {
        /* Fail the whole request rather than return a short count: the
         * kernel takes a short read for end of file and hands the caller
         * zeros for the rest. */
        int rr = blk < block_count
                     ? parity_recover_block(s, drive_idx, pos_start + blk, tmp)
                     : -1;
        if (rr != 0) {
            /* Not the data: the block comes out of parity unlike the one
             * whose checksum was taken (sums.h). */
            if (rr == LR_RECOVER_BAD)
                fprintf(stderr, "liveraid: %s: the block at offset %llu, "
                                "rebuilt from parity, does not match its "
                                "checksum: a block it was rebuilt from has "
                                "gone bad.  Run a scrub.\n", f->vpath,
                        (unsigned long long)blk * bs);
            free(tmp);
            rc = -EIO;
            goto out;
        }
        off_t    blk_base   = (off_t)blk * bs;
        off_t    cur        = offset + total;
        off_t    copy_start = (cur > blk_base) ? (cur - blk_base) : 0;
        size_t   copy_len   = bs - (size_t)copy_start;
        if (copy_len > size - (size_t)total)
            copy_len = size - (size_t)total;
        memcpy(buf + total, (char *)tmp + copy_start, copy_len);
        total += (ssize_t)copy_len;
    }

    free(tmp);
    rc = (int)total;
out:
    pthread_rwlock_unlock(&s->state_lock);
    pthread_rwlock_unlock(&s->write_lock);
    return rc;
}

static int lr_read(const char *path, char *buf, size_t size, off_t offset,
                   struct fuse_file_info *fi)
{
    (void)path;
    lr_fh_t  *fh = (lr_fh_t *)(uintptr_t)fi->fh;
    lr_state *s  = g_state;
    size_t    done = 0;

    int fd = handle_fd(s, fh);

    if (fd >= 0) {
        /* Read until the request is full.  A buffered pread that meets an
         * unreadable region returns the bytes before it and reports EIO only
         * on the next call, so one short count says nothing about whether
         * the file ends there. */
        while (done < size) {
            ssize_t n = pread(fd, buf + done, size - done,
                              offset + (off_t)done);
            if (n > 0) {
                done += (size_t)n;
                continue;
            }
            if (n == 0)
                break;                  /* the real file ends here */
            if (errno == EINTR)
                continue;
            if (!backing_unavailable(errno))
                return done > 0 ? (int)done : -errno;
            break;                      /* unreadable: recover the rest */
        }
        if (done == size)
            return (int)done;

        /* Short of the request.  That is the end of the file only if the
         * record agrees; anything missing before the recorded size has to
         * come from parity, never be passed off as end of file. */
        pthread_rwlock_rdlock(&s->state_lock);
        int64_t file_size = fh->file->size;
        int     gone      = fh->file->unlinked;
        pthread_rwlock_unlock(&s->state_lock);
        if (gone || (int64_t)(offset + (off_t)done) >= file_size)
            return (int)done;
    }

    /* EIO, a real file shorter than its record, or a dead drive (fd == -1):
     * transparent recovery from parity for what is still missing. */
    int rc = recover_range(s, fh->file, buf + done, size - done,
                           offset + (off_t)done);
    if (rc < 0)
        return rc;
    return (int)done + rc;
}

/*--------------------------------------------------------------------
 * create
 *------------------------------------------------------------------*/
static int lr_create(const char *path, mode_t mode,
                     struct fuse_file_info *fi)
{
    lr_state *s = g_state;

    if (path_too_long(s, path))
        return -ENAMETOOLONG;
    if (is_fuse_hidden(path))
        return -EPERM;
    if (fi->flags & O_DIRECT)
        fi->direct_io = 1;

    lr_fh_t *fh = calloc(1, sizeof(lr_fh_t));
    if (!fh)
        return -ENOMEM;
    int writing = (fi->flags & O_ACCMODE) != O_RDONLY;

    pthread_rwlock_wrlock(&s->state_lock);

    lr_file *f = state_find_file(s, path);
    int fd = -1;

    if (!f) {
        if (drive_is_reserved(s, path)) {
            pthread_rwlock_unlock(&s->state_lock);
            free(fh);
            return -EPERM;
        }
        /* The kernel looked the name up first; only records can have
         * appeared since (a real directory there fails the exclusive open
         * below).  is_any_dir would cost an lstat per drive per create. */
        if (state_find_symlink(s, path) || state_find_dir(s, path)) {
            pthread_rwlock_unlock(&s->state_lock);
            free(fh);
            return -EEXIST;
        }

        /* Pick a drive; if it cannot take the file (full, read-only, gone
         * underneath, refused), try the others before giving up. */
        unsigned char tried[LR_DRIVE_MAX] = { 0 };
        int first_err = 0;
        for (;;) {
            unsigned d = state_pick_drive_except(s, tried);
            if (d == UINT32_MAX) {
                pthread_rwlock_unlock(&s->state_lock);
                free(fh);
                return first_err ? -first_err : -ENOSPC;
            }
            tried[d] = 1;

            char real[PATH_MAX];
            real_path_on_drive(s, d, path, real, sizeof(real));
            int perr = mkdirs_p(s, d, real);

            /* O_EXCL: a real file already there that the content file does
             * not know is never silently taken over as this new, empty one. */
            if (perr) {
                fd    = -1;
                errno = perr;
            } else {
                fd = dc_open(s, d, real,
                             backing_flags(fi->flags) | O_CREAT | O_EXCL,
                             real_file_mode(mode));
            }
            if (fd >= 0) {
                f = lr_file_new(s, d, path);
                if (!f) {
                    dc_close(s, d, fd);
                    dc_unlink(s, d, real);
                    pthread_rwlock_unlock(&s->state_lock);
                    free(fh);
                    return -ENOMEM;
                }
                f->parity_pos_start = 0;     /* no blocks yet */
                f->mode = S_IFREG | (mode & 07777);
                f->uid  = getuid();
                f->gid  = getgid();
                struct stat st;
                if (dc_fstat(s, d, fd, &st) == 0) {
                    f->uid        = st.st_uid;
                    f->gid        = st.st_gid;
                    f->mtime_sec  = st.st_mtim.tv_sec;
                    f->mtime_nsec = st.st_mtim.tv_nsec;
                } else {
                    struct timespec now;
                    clock_gettime(CLOCK_REALTIME, &now);
                    f->mtime_sec  = now.tv_sec;
                    f->mtime_nsec = now.tv_nsec;
                }
                give_to_caller(s, d, real, fd, &f->uid, &f->gid);

                state_insert_file(s, f);     /* no blocks: not indexed */
                intent_log_file(s, f);
                touch_parent(s, path);
                break;
            }

            int err = errno;
            if (err == EEXIST) {
                /* A stray: a file left by a crash, written behind liveraid's
                 * back, or there before the drive joined.  Adopt it (with
                 * parity) and open it as the existing file it is. */
                struct stat st;
                if (dc_lstat(s, d, real, &st) != 0 || !S_ISREG(st.st_mode) ||
                    !(f = import_adopt_file(s, d, path, real, &st))) {
                    pthread_rwlock_unlock(&s->state_lock);
                    free(fh);
                    return -EEXIST;
                }
                fprintf(stderr, "liveraid: %s was on drive '%s' but not in the "
                                "content file; adopted\n", path,
                        s->drives[d].name);
                break;
            }
            if (err != EROFS && err != ENOSPC && err != EDQUOT &&
                err != EACCES && err != EPERM && err != ENOENT && err != EIO) {
                pthread_rwlock_unlock(&s->state_lock);
                free(fh);
                return -err;
            }
            if (!first_err)
                first_err = err;
        }
    }

    if (fd < 0) {
        /* An existing file: open it as open(2) would. */
        if (fi->flags & O_EXCL) {
            pthread_rwlock_unlock(&s->state_lock);
            free(fh);
            return -EEXIST;
        }
        if (writing && state_drive_absent(s, f->drive_idx)) {
            pthread_rwlock_unlock(&s->state_lock);
            free(fh);
            return -EROFS;
        }
        /* Without O_CREAT: a record whose real file is gone must not get an
         * empty real file under it. */
        fd = dc_open(s, f->drive_idx, f->real_path,
                     backing_flags(fi->flags) & ~(O_CREAT | O_EXCL), 0);
        if (fd < 0) {
            int saved = errno;
            pthread_rwlock_unlock(&s->state_lock);
            free(fh);
            return -saved;
        }
        if (fi->flags & O_TRUNC)
            file_emptied(s, f, fd);
    }

    f->open_count++;
    f->change_seq++;
    fh->fd     = fd;
    fh->file   = f;
    fh->writer = writing;
    if (writing)
        s->drives[f->drive_idx].writers++;
    pthread_rwlock_unlock(&s->state_lock);

    fi->fh = (uint64_t)(uintptr_t)fh;
    return 0;
}

/*--------------------------------------------------------------------
 * symlink / readlink
 *------------------------------------------------------------------*/
static int lr_do_symlink(const char *target, const char *link_path)
{
    lr_state *s = g_state;

    if (strlen(target) >= PATH_MAX || path_too_long(s, link_path) ||
        name_too_long(link_path))
        return -ENAMETOOLONG;
    if (is_fuse_hidden(link_path))
        return -EPERM;

    pthread_rwlock_wrlock(&s->state_lock);

    if (drive_is_reserved(s, link_path)) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EPERM;
    }
    if (state_find_file(s, link_path) || state_find_symlink(s, link_path) ||
        is_any_dir(s, link_path)) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EEXIST;
    }

    lr_symlink *sl = lr_symlink_new(link_path, target);
    if (!sl) {
        pthread_rwlock_unlock(&s->state_lock);
        return -ENOMEM;
    }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    sl->mtime_sec  = now.tv_sec;
    sl->mtime_nsec = now.tv_nsec;
    sl->uid       = (uid_t)fuse_get_context()->uid;
    sl->gid       = (gid_t)fuse_get_context()->gid;

    state_insert_symlink(s, sl);
    intent_log_symlink(s, sl);
    touch_parent(s, link_path);
    pthread_rwlock_unlock(&s->state_lock);
    return 0;
}

static int lr_readlink(const char *path, char *buf, size_t size)
{
    lr_state *s = g_state;

    pthread_rwlock_rdlock(&s->state_lock);
    lr_symlink *sl = state_find_symlink(s, path);
    if (!sl) {
        pthread_rwlock_unlock(&s->state_lock);
        return -ENOENT;
    }
    /* readlink must null-terminate; truncate to size-1 if necessary */
    size_t len = strlen(sl->target);
    if (len >= size)
        len = size - 1;
    memcpy(buf, sl->target, len);
    buf[len] = '\0';
    pthread_rwlock_unlock(&s->state_lock);
    return 0;
}

/*--------------------------------------------------------------------
 * unlink
 *------------------------------------------------------------------*/
static int lr_unlink(const char *path)
{
    lr_state *s = g_state;

    pthread_rwlock_wrlock(&s->state_lock);

    lr_file *f = state_find_file(s, path);
    if (!f) {
        lr_symlink *sl = state_remove_symlink(s, path);
        if (sl) {
            intent_log_unlink(s, path);
            touch_parent(s, path);
            pthread_rwlock_unlock(&s->state_lock);
            lr_symlink_free(sl);
            return 0;
        }
        pthread_rwlock_unlock(&s->state_lock);
        /* libfuse's unlink of a hidden name after the last close: the file
         * went when it was hidden (is_fuse_hidden). */
        return is_fuse_hidden(path) ? 0 : -ENOENT;
    }

    /* On a missing drive the real file is out of reach: dropping the record
     * would leave it to reappear when the drive returns. */
    if (state_drive_absent(s, f->drive_idx)) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EROFS;
    }

    /* The real file first, under the lock: if it cannot be removed the file
     * stays, record and all, rather than live on outside the array. */
    if (dc_unlink(s, f->drive_idx, f->real_path) != 0 && errno != ENOENT) {
        int saved = errno;
        pthread_rwlock_unlock(&s->state_lock);
        return -saved;
    }
    file_drop(s, f);
    intent_log_unlink(s, path);
    touch_parent(s, path);

    pthread_rwlock_unlock(&s->state_lock);
    return 0;
}

/*--------------------------------------------------------------------
 * rename
 *------------------------------------------------------------------*/

/* Fallback definitions in case the libc/kernel headers don't expose them */
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1u << 0)
#endif

/* Move a real file out of the way, to a name of its own next to it on the
 * same drive, before a rename that replaces it from another drive: until
 * that rename is done it can be put back.  0 with *aside set ("" if there
 * was nothing to move), or -1 with errno. */
static int set_aside(lr_state *s, unsigned d, const char *real,
                     char *aside, size_t sz)
{
    static unsigned seq;
    aside[0] = '\0';
    for (int tries = 0; tries < 100; tries++) {
        struct stat st;
        int n = snprintf(aside, sz, "%s.lr-replaced-%u", real, ++seq);
        if (n < 0 || (size_t)n >= sz) {
            aside[0] = '\0';
            errno = ENAMETOOLONG;
            return -1;
        }
        if (dc_lstat(s, d, aside, &st) == 0)
            continue;                       /* taken: another name */
        if (errno != ENOENT)
            break;
        if (dc_rename(s, d, real, aside) == 0)
            return 0;
        if (errno == ENOENT) {              /* nothing there to move */
            aside[0] = '\0';
            return 0;
        }
        break;
    }
    int e = errno ? errno : EEXIST;
    aside[0] = '\0';
    errno = e;
    return -1;
}

static int lr_rename(const char *from, const char *to, unsigned int flags)
{
    /* Only RENAME_NOREPLACE is supported: an atomic exchange cannot be
     * made across drives, and a whiteout cannot be made at all. */
    if (flags & ~RENAME_NOREPLACE)
        return -EINVAL;

    lr_state *s = g_state;

    if (is_fuse_hidden(to)) {
        /* libfuse hiding an open file: this is its unlink. */
        pthread_rwlock_rdlock(&s->state_lock);
        int is_file = state_find_file(s, from) != NULL;
        pthread_rwlock_unlock(&s->state_lock);
        return is_file ? lr_unlink(from) : -EPERM;
    }

    if (path_too_long(s, to) || name_too_long(to))
        return -ENAMETOOLONG;

    pthread_rwlock_wrlock(&s->state_lock);

    if (drive_is_reserved(s, to)) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EPERM;
    }

    lr_file *f = state_find_file(s, from);
    if (!f) {
        /* Not a file — check if it's a directory */
        if (!is_any_dir(s, from)) {
            /* Check if it's a symlink */
            lr_symlink *sl = state_find_symlink(s, from);
            if (!sl) {
                pthread_rwlock_unlock(&s->state_lock);
                return -ENOENT;
            }
            if (strcmp(from, to) == 0) {
                pthread_rwlock_unlock(&s->state_lock);
                return 0;
            }
            if ((flags & RENAME_NOREPLACE) &&
                (state_find_file(s, to) || state_find_symlink(s, to))) {
                pthread_rwlock_unlock(&s->state_lock);
                return -EEXIST;
            }
            if (!state_find_file(s, to) && !state_find_symlink(s, to) &&
                is_any_dir(s, to)) {
                pthread_rwlock_unlock(&s->state_lock);
                return -EISDIR;
            }
            /* The new path is made before anything is removed. */
            char *new_vpath = strdup(to);
            if (!new_vpath) {
                pthread_rwlock_unlock(&s->state_lock);
                return -ENOMEM;
            }
            /* Remove whatever the rename overwrites: a symlink or a file.
             * A file's real file goes first; one that cannot go (or is on a
             * missing drive) stops the rename. */
            lr_file *old_file = state_find_file(s, to);
            if (old_file) {
                int refuse = 0;
                if (state_drive_absent(s, old_file->drive_idx))
                    refuse = -EROFS;
                else if (dc_unlink(s, old_file->drive_idx, old_file->real_path) != 0 &&
                         errno != ENOENT)
                    refuse = -errno;
                if (refuse) {
                    pthread_rwlock_unlock(&s->state_lock);
                    free(new_vpath);
                    return refuse;
                }
                file_drop(s, old_file);
            }
            lr_symlink *old_dest = state_remove_symlink(s, to);
            /* Re-key the symlink under the new path */
            state_move_symlink(s, sl, new_vpath);
            intent_log_rename(s, from, to);
            touch_parent(s, from);
            touch_parent(s, to);
            pthread_rwlock_unlock(&s->state_lock);
            lr_symlink_free(old_dest);
            return 0;
        }

        /* ---- A directory ---- */
        if (strcmp(from, to) == 0) {
            pthread_rwlock_unlock(&s->state_lock);
            return 0;
        }

        size_t from_len = strlen(from);

        /* Not into itself.  (The kernel refuses this before asking.) */
        if (path_is_under(to, from, from_len)) {
            pthread_rwlock_unlock(&s->state_lock);
            return -EINVAL;
        }

        /* A drive that is missing cannot have its part of the directory
         * moved: its files would keep real paths under the old name.  (What
         * else it holds of the directory is removed when it is back:
         * dir_gone_from_absent.) */
        {
            size_t to_len = strlen(to), longest = 0;
            lr_list_node *node;
            for (node = lr_list_head(&s->file_list); node; node = node->next) {
                lr_file *c = (lr_file *)node->data;
                if (!path_is_under(c->vpath, from, from_len))
                    continue;
                if (state_drive_absent(s, c->drive_idx)) {
                    pthread_rwlock_unlock(&s->state_lock);
                    return -EROFS;
                }
                if (strlen(c->vpath) > longest)
                    longest = strlen(c->vpath);
            }
            for (node = lr_list_head(&s->symlink_list); node; node = node->next) {
                lr_symlink *c = (lr_symlink *)node->data;
                if (path_is_under(c->vpath, from, from_len) &&
                    strlen(c->vpath) > longest)
                    longest = strlen(c->vpath);
            }
            for (node = lr_list_head(&s->dir_list); node; node = node->next) {
                lr_dir *c = (lr_dir *)node->data;
                if (path_is_under(c->vpath, from, from_len) &&
                    strlen(c->vpath) > longest)
                    longest = strlen(c->vpath);
            }
            /* Every name below must still fit once renamed. */
            if (longest > from_len && to_len > from_len) {
                char probe[PATH_MAX];
                size_t grown = longest + (to_len - from_len);
                if (grown >= sizeof(probe) - 1) {
                    pthread_rwlock_unlock(&s->state_lock);
                    return -ENAMETOOLONG;
                }
                memset(probe, 'x', grown);
                probe[grown] = '\0';
                if (path_too_long(s, probe)) {
                    pthread_rwlock_unlock(&s->state_lock);
                    return -ENAMETOOLONG;
                }
            }
        }

        /* A directory without a record gets one, with what its backing
         * directory says, so that its inode number moves with it rather
         * than being made from the new path (see LR_INO_ROOT). */
        if (!state_find_dir(s, from)) {
            lr_dir *fd = dir_get_or_create(s, from);
            if (!fd) {
                pthread_rwlock_unlock(&s->state_lock);
                return -ENOMEM;
            }
            intent_log_dir(s, fd);
        }

        /* What is at the destination decides whether this can be done at
         * all, and it has to be decided before anything is moved: a rename
         * that fails must leave both trees as they were. */
        int to_is_file = state_find_file(s, to) || state_find_symlink(s, to);
        int to_is_dir  = !to_is_file && is_any_dir(s, to);
        int refuse = 0;
        if ((flags & RENAME_NOREPLACE) && (to_is_file || to_is_dir))
            refuse = -EEXIST;
        else if (to_is_file)
            refuse = -ENOTDIR;
        else if (to_is_dir && dir_has_entries(s, to))
            refuse = -ENOTEMPTY;
        if (refuse) {
            pthread_rwlock_unlock(&s->state_lock);
            return refuse;
        }

        /* An empty directory at the destination is replaced: take its
         * backing directories away first.  One that turns out to hold
         * something the content file does not know of stops the rename
         * here, before the source has been touched. */
        if (to_is_dir) {
            for (unsigned i = 0; i < s->drive_count; i++) {
                char real_to[PATH_MAX];
                real_path_on_drive(s, i, to, real_to, sizeof(real_to));
                if (dc_rmdir(s, i, real_to) != 0 && errno != ENOENT) {
                    int saved = errno;
                    pthread_rwlock_unlock(&s->state_lock);
                    return -saved;
                }
            }
        }

        /* Rename the real backing directory on each drive that has it.  The
         * destination's parent may not exist on that drive yet (it does on
         * whichever drives hold files in it): create it as a file create
         * would.  If any drive fails, the ones already done are put back.
         * Files below move with it: path_seq first (see lr_state). */
        __atomic_fetch_add(&s->path_seq, 1, __ATOMIC_SEQ_CST);
        int rc = 0;
        unsigned char moved[LR_DRIVE_MAX] = { 0 };
        for (unsigned i = 0; i < s->drive_count && rc == 0; i++) {
            char real_from[PATH_MAX], real_to[PATH_MAX];
            real_path_on_drive(s, i, from, real_from, sizeof(real_from));
            real_path_on_drive(s, i, to,   real_to,   sizeof(real_to));
            struct stat st;
            if (dc_lstat(s, i, real_from, &st) == 0 && S_ISDIR(st.st_mode)) {
                int perr = mkdirs_p(s, i, real_to);
                if (perr)
                    rc = -perr;
                else if (dc_rename(s, i, real_from, real_to) != 0)
                    rc = -errno;
                else
                    moved[i] = 1;
            }
        }

        /* The directory that was at the destination is gone, and with it
         * its record: the one that arrives brings its own.  Then every
         * record at or below the directory is re-keyed; if memory runs out
         * for that, nothing has changed in the tables, and the backing
         * directories go back as for a failed drive. */
        lr_dir *dest_rec = NULL;
        if (rc == 0) {
            dest_rec = state_remove_dir(s, to);
            if (state_rename_tree(s, from, to) != 0) {
                if (dest_rec)
                    state_insert_dir(s, dest_rec);
                dest_rec = NULL;
                rc = -ENOMEM;
            }
        }
        if (rc != 0) {
            for (unsigned i = 0; i < s->drive_count; i++) {
                if (!moved[i])
                    continue;
                char real_from[PATH_MAX], real_to[PATH_MAX];
                real_path_on_drive(s, i, from, real_from, sizeof(real_from));
                real_path_on_drive(s, i, to,   real_to,   sizeof(real_to));
                if (dc_rename(s, i, real_to, real_from) != 0)
                    fprintf(stderr, "liveraid: rename of '%s' failed and "
                                    "'%s' could not be moved back to '%s': "
                                    "%s\n", from, real_to, real_from,
                            strerror(errno));
            }
            pthread_rwlock_unlock(&s->state_lock);
            return rc;
        }

        lr_dir_free(dest_rec);
        intent_log_rename(s, from, to);
        dir_gone_from_absent(s, from);
        touch_parent(s, from);
        touch_parent(s, to);

        pthread_rwlock_unlock(&s->state_lock);
        return 0;
    }

    /* Trivial self-rename */
    if (strcmp(from, to) == 0) {
        pthread_rwlock_unlock(&s->state_lock);
        return 0;
    }

    /* RENAME_NOREPLACE: fail if destination already exists */
    if ((flags & RENAME_NOREPLACE) &&
        (state_find_file(s, to) || state_find_symlink(s, to))) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EEXIST;
    }

    /* Locate existing destination entry before we modify anything */
    lr_file *existing = state_find_file(s, to);

    /* Nothing on a missing drive can be changed. */
    if (state_drive_absent(s, f->drive_idx) ||
        (existing && existing->drive_idx != f->drive_idx &&
         state_drive_absent(s, existing->drive_idx))) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EROFS;
    }
    if (!existing && !state_find_symlink(s, to) && is_any_dir(s, to)) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EISDIR;
    }

    char old_real[PATH_MAX];
    snprintf(old_real, sizeof(old_real), "%s", f->real_path);

    char new_real[PATH_MAX];
    const char *rel = to[0] == '/' ? to + 1 : to;
    snprintf(new_real, sizeof(new_real), "%s%s",
             s->drives[f->drive_idx].dir, rel);

    /* The new paths are made before anything changes; the old ones are
     * kept until the rename has been done. */
    char *new_vpath = strdup(to);
    char *new_rpath = strdup(new_real);
    if (!new_vpath || !new_rpath) {
        free(new_vpath);
        free(new_rpath);
        pthread_rwlock_unlock(&s->state_lock);
        return -ENOMEM;
    }
    char *old_vpath = f->vpath, *old_rpath = f->real_path;

    __atomic_fetch_add(&s->path_seq, 1, __ATOMIC_SEQ_CST);  /* see lr_state */

    /* A file at the destination on another drive is not replaced by
     * rename(2): its real file is moved aside first (if that cannot be
     * done, nothing changes), and removed once the rename is done. Left
     * where it is, it would resurface under a later create of the name. */
    char aside[PATH_MAX + 32] = "";
    unsigned ed = existing ? existing->drive_idx : 0;
    if (existing && ed != f->drive_idx &&
        set_aside(s, ed, existing->real_path, aside, sizeof(aside)) != 0) {
        int e = errno;
        free(new_vpath);
        free(new_rpath);
        pthread_rwlock_unlock(&s->state_lock);
        return -e;
    }

    state_unlink_file(s, f);
    f->vpath     = new_vpath;
    f->real_path = new_rpath;

    /* Create parent directories for new path, inheriting modes */
    int saved = mkdirs_p(s, f->drive_idx, new_real);

    if (!saved && dc_rename(s, f->drive_idx, old_real, new_real) != 0)
        saved = errno;
    if (saved) {
        /* Rollback: restore f to its original path, and the file it was
         * to replace to its place. */
        f->vpath     = old_vpath;
        f->real_path = old_rpath;
        free(new_vpath);
        free(new_rpath);
        state_insert_file(s, f);
        if (aside[0] && dc_rename(s, ed, aside, existing->real_path) != 0)
            fprintf(stderr, "liveraid: rename over %s failed, and the file "
                            "it was to replace could not be put back from "
                            "'%s': %s\n", to, aside, strerror(errno));
        pthread_rwlock_unlock(&s->state_lock);
        return -saved;
    }
    free(old_vpath);
    free(old_rpath);

    /* rename() succeeded: discard whatever was at the destination.  A file
     * on the same drive was replaced by rename(2) itself; one on another
     * drive was moved aside above. */
    if (existing) {
        if (aside[0] && dc_unlink(s, ed, aside) != 0 && errno != ENOENT)
            fprintf(stderr, "liveraid: rename over %s: the replaced file, "
                            "moved aside to '%s', could not be removed: %s\n",
                    to, aside, strerror(errno));
        file_drop(s, existing);
    }
    lr_symlink_free(state_remove_symlink(s, to));

    /* f was out of file_list while the destination was dropped: an index
     * rebuilt in between (only after a failed update) is missing it. */
    state_insert_file(s, f);
    if (f->block_count > 0 &&
        state_find_file_at_pos(s, f->drive_idx, f->parity_pos_start) != f)
        state_rebuild_pos_index(s, f->drive_idx);
    f->change_seq++;
    intent_log_rename(s, from, to);
    touch_parent(s, from);
    touch_parent(s, to);

    pthread_rwlock_unlock(&s->state_lock);
    return 0;
}

/*--------------------------------------------------------------------
 * mkdir / rmdir
 *------------------------------------------------------------------*/
static int lr_mkdir(const char *path, mode_t mode)
{
    lr_state *s = g_state;

    if (path_too_long(s, path))
        return -ENAMETOOLONG;
    if (is_fuse_hidden(path))
        return -EPERM;

    /* Pre-allocate the dir record before taking the lock to avoid
     * holding wrlock during malloc (which may block). */
    lr_dir *d = lr_dir_new(path);
    if (!d)
        return -ENOMEM;

    pthread_rwlock_wrlock(&s->state_lock);

    if (drive_is_reserved(s, path)) {
        pthread_rwlock_unlock(&s->state_lock);
        lr_dir_free(d);
        return -EPERM;
    }
    /* One record per directory: a directory that exists only as a record
     * (its backing directory was on a drive that is gone) exists. */
    if (state_find_file(s, path) || state_find_symlink(s, path) ||
        is_any_dir(s, path)) {
        pthread_rwlock_unlock(&s->state_lock);
        lr_dir_free(d);
        return -EEXIST;
    }

    unsigned char tried[LR_DRIVE_MAX] = { 0 };
    int first_err = 0;
    char real[PATH_MAX];
    unsigned drive_idx;
    for (;;) {
        drive_idx = state_pick_drive_except(s, tried);
        if (drive_idx == UINT32_MAX) {
            pthread_rwlock_unlock(&s->state_lock);
            lr_dir_free(d);
            return first_err ? -first_err : -ENOSPC;
        }
        tried[drive_idx] = 1;
        real_path_on_drive(s, drive_idx, path, real, sizeof(real));

        /* Ensure parent directories exist on this drive before mkdir. */
        int perr = mkdirs_p(s, drive_idx, real);

        /* Keep wrlock held through mkdir: prevents a concurrent lr_mkdir for
         * the same path from inserting a duplicate dir_table entry. */
        if (!perr && dc_mkdir(s, drive_idx, real, real_dir_mode(mode)) == 0)
            break;
        int err = perr ? perr : errno;
        if (err != EROFS && err != ENOSPC && err != EDQUOT && err != EACCES &&
            err != EPERM && err != ENOENT && err != EIO) {
            pthread_rwlock_unlock(&s->state_lock);
            lr_dir_free(d);
            return -err;
        }
        if (!first_err)
            first_err = err;
    }

    /* Record directory metadata in dir_table: the mode asked for, the
     * owner the directory got (the caller's, see give_to_caller). */
    d->mode = S_IFDIR | (mode & 07777);
    d->uid  = getuid();
    d->gid  = getgid();
    struct stat st;
    if (dc_lstat(s, drive_idx, real, &st) == 0) {
        d->uid        = st.st_uid;
        d->gid        = st.st_gid;
        d->mtime_sec  = st.st_mtim.tv_sec;
        d->mtime_nsec = st.st_mtim.tv_nsec;
    }
    give_to_caller(s, drive_idx, real, -1, &d->uid, &d->gid);
    state_insert_dir(s, d);
    intent_log_dir(s, d);
    touch_parent(s, path);

    pthread_rwlock_unlock(&s->state_lock);
    return 0;
}

static int lr_rmdir(const char *path)
{
    lr_state *s = g_state;

    /* Hold the write lock throughout so nothing can be created in the
     * directory between the emptiness check and its removal. */
    pthread_rwlock_wrlock(&s->state_lock);

    if (dir_has_entries(s, path)) {
        pthread_rwlock_unlock(&s->state_lock);
        return -ENOTEMPTY;
    }

    /* Where is it, and does any backing directory hold something the
     * content file does not know?  Only drives that are present and do have
     * the directory are touched: an error from one that never had it says
     * nothing about the directory.  (A backing directory on a missing drive
     * is removed when the drive is back: dir_gone_from_absent.) */
    unsigned char has[LR_DRIVE_MAX] = { 0 };
    uint64_t untracked[4] = { 0 };
    int any_untracked = 0;
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        struct stat st;
        if (state_drive_absent(s, i))
            continue;
        real_path_on_drive(s, i, path, real, sizeof(real));
        if (dc_lstat(s, i, real, &st) != 0 || !S_ISDIR(st.st_mode))
            continue;
        has[i] = 1;
        if (dc_dir_has_entries(s, i, real) == 1) {
            untracked[i / 64] |= 1ull << (i % 64);
            any_untracked = 1;
        }
    }

    if (any_untracked) {
        /* Not empty after all.  Make what is in it visible (adopt it), so
         * it can be seen and removed through the mount. */
        pthread_rwlock_unlock(&s->state_lock);
        lr_import_result r;
        import_untracked(s, untracked, path, 1, &r);
        if (r.files || r.symlinks)
            fprintf(stderr, "liveraid: rmdir %s: adopted %u file(s) and %u "
                            "symlink(s) found in it on the drives\n",
                    path, r.files, r.symlinks);
        return -ENOTEMPTY;
    }

    int rc = 0;
    for (unsigned i = 0; i < s->drive_count && rc == 0; i++) {
        if (!has[i])
            continue;
        char real[PATH_MAX];
        real_path_on_drive(s, i, path, real, sizeof(real));
        if (dc_rmdir(s, i, real) != 0 && errno != ENOENT)
            rc = -errno;
    }
    if (rc != 0) {
        /* The directory is still there on at least that drive. */
        pthread_rwlock_unlock(&s->state_lock);
        return rc;
    }

    lr_dir *d = state_remove_dir(s, path);
    intent_log_rmdir(s, path);
    dir_gone_from_absent(s, path);
    touch_parent(s, path);
    pthread_rwlock_unlock(&s->state_lock);
    lr_dir_free(d);
    return 0;
}

/*
 * Give f new_blocks positions, more than it has (state_file_grow), unless a
 * parity volume is full.  Returns 0 with *dstart and *dcount the positions
 * whose parity the caller must mark dirty (a range the file moved from is
 * marked here), or -EFBIG / -ENOSPC with f's positions as they were.
 * Caller holds state_lock (wrlock).
 */
static int file_grow_positions(lr_state *s, lr_file *f, uint64_t new_blocks,
                               uint32_t *dstart, uint32_t *dcount)
{
    if (new_blocks > LR_MAX_FILE_BLOCKS)
        return -EFBIG;

    /* A parity volume is full: data that parity cannot cover is not taken
     * on.  Writes within what files already hold go on. */
    if (s->parity && __atomic_load_n(&s->parity->nospace, __ATOMIC_RELAXED))
        return -ENOSPC;

    uint32_t ostart = 0, ocount = 0;
    int rc = state_file_grow(s, f, new_blocks, dstart, dcount, &ostart, &ocount);
    if (rc == 0 && ocount > 0 && s->journal)
        journal_mark_dirty_range(s->journal, f->drive_idx, ostart, ocount);
    return rc;
}

/*--------------------------------------------------------------------
 * truncate
 *------------------------------------------------------------------*/
static int lr_truncate(const char *path, off_t size,
                       struct fuse_file_info *fi)
{
    lr_state *s = g_state;
    lr_fh_t  *fh = fi && fi->fh ? (lr_fh_t *)(uintptr_t)fi->fh : NULL;
    int       fd = fh ? __atomic_load_n(&fh->fd, __ATOMIC_ACQUIRE) : -1;

    pthread_rwlock_wrlock(&s->state_lock);

    /* ftruncate acts on the handle (the file it was opened on, whatever its
     * name now), and must work whatever the file's mode says. */
    lr_file *f = fh ? fh->file : path ? state_find_file(s, path) : NULL;
    if (f && f->unlinked) {
        /* Unlinked while open: its real file has no name and no parity,
         * only the handle's descriptor. */
        int fd = fh ? __atomic_load_n(&fh->fd, __ATOMIC_ACQUIRE) : -1;
        pthread_rwlock_unlock(&s->state_lock);
        if (fd < 0)
            return -EIO;
        return ftruncate(fd, size) != 0 ? -errno : 0;
    }
    if (!f) {
        pthread_rwlock_unlock(&s->state_lock);
        return -ENOENT;
    }
    if (state_drive_absent(s, f->drive_idx)) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EROFS;
    }

    /* A size the positions cannot cover is refused before anything is
     * done. */
    uint64_t new_blocks64 = blocks_for_size64((uint64_t)size, s->cfg.block_size);
    if (new_blocks64 > LR_MAX_FILE_BLOCKS) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EFBIG;
    }

    unsigned dix = f->drive_idx;
    int rc = fd >= 0 ? dc_ftruncate(s, dix, fd, size)
                     : dc_truncate(s, dix, f->real_path, size);
    if (rc != 0) {
        int saved = errno;
        pthread_rwlock_unlock(&s->state_lock);
        return -saved;
    }

    uint32_t old_blocks = f->block_count;
    uint32_t new_blocks = (uint32_t)new_blocks64;
    int64_t  old_size   = f->size;
    lr_pos_allocator *pa = &s->drives[f->drive_idx].pos_alloc;

    if (new_blocks > old_blocks) {
        uint32_t dirty_start, dirty_count;
        int grc = file_grow_positions(s, f, new_blocks, &dirty_start, &dirty_count);
        if (grc != 0) {
            /* No positions for the new size: put the real file back as it
             * was (it only grew, so nothing is lost) and refuse. */
            if ((fd >= 0 ? dc_ftruncate(s, dix, fd, old_size)
                         : dc_truncate(s, dix, f->real_path, old_size)) != 0)
                fprintf(stderr, "liveraid: %s: cannot undo a truncate that "
                                "found no parity positions: %s\n", f->vpath,
                        strerror(errno));
            pthread_rwlock_unlock(&s->state_lock);
            return grc;
        }
        if (s->journal)
            journal_mark_dirty_range(s->journal, f->drive_idx, dirty_start,
                                     dirty_count);
    } else if (new_blocks < old_blocks) {
        uint32_t old_start = f->parity_pos_start;
        if (s->journal)
            journal_mark_dirty_range(s->journal, f->drive_idx,
                                     old_start + new_blocks,
                                     old_blocks - new_blocks);
        free_positions(pa, old_start + new_blocks, old_blocks - new_blocks);
        f->block_count = new_blocks;
        if (new_blocks == 0)
            f->parity_pos_start = 0;    /* meaningless with no blocks */
        state_index_update(s, f, old_start, old_blocks);
    }

    f->size = (int64_t)size;
    f->change_seq++;
    drop_suid_sgid(f, fd);
    {
        struct stat st;
        if ((fd >= 0 ? dc_fstat(s, dix, fd, &st)
                     : dc_lstat(s, dix, f->real_path, &st)) == 0) {
            f->mtime_sec  = st.st_mtim.tv_sec;
            f->mtime_nsec = st.st_mtim.tv_nsec;
        }
    }

    /* A shrink that ends inside a block cuts the tail off the block that is
     * now the last one: bytes that parity still encodes as data have become
     * zero padding, so that position must be recomputed too.  This holds
     * whether or not whole blocks were freed as well. */
    if ((int64_t)size < old_size && new_blocks > 0 && new_blocks <= old_blocks &&
        (uint64_t)size % s->cfg.block_size != 0 && s->journal)
        journal_mark_dirty_range(s->journal, f->drive_idx,
                                 f->parity_pos_start + new_blocks - 1, 1);

    intent_log_file(s, f);

    pthread_rwlock_unlock(&s->state_lock);
    return 0;
}

/*--------------------------------------------------------------------
 * statfs
 *------------------------------------------------------------------*/
static int lr_statfs(const char *path, struct statvfs *sv)
{
    (void)path;
    lr_state *s = g_state;

    memset(sv, 0, sizeof(*sv));

    unsigned count = s->drive_count;        /* fixed while mounted */

    /* Accumulate in bytes so drives with different f_frsize are comparable.
     * Each filesystem counts once, however many drives share it, and a
     * missing drive (its directory may be an empty mountpoint on the
     * parent filesystem) or a hung one not at all. */
    uint64_t total_bytes = 0, free_bytes = 0, avail_bytes = 0;
    uint64_t files = 0, ffree = 0, favail = 0;
    unsigned long bsize = 4096;
    dev_t    seen[LR_DRIVE_MAX];
    unsigned nseen = 0;

    for (unsigned i = 0; i < count; i++) {
        if (state_drive_absent(s, i))
            continue;
        const char *dir = s->drives[i].dir;    /* fixed while mounted */

        struct stat dst;
        struct statvfs dsv;
        if (dc_stat(s, i, dir, &dst) != 0 || dc_statvfs(s, i, dir, &dsv) != 0)
            continue;
        unsigned k = 0;
        while (k < nseen && seen[k] != dst.st_dev)
            k++;
        if (k < nseen)
            continue;
        seen[nseen++] = dst.st_dev;
        total_bytes += (uint64_t)dsv.f_blocks * dsv.f_frsize;
        free_bytes  += (uint64_t)dsv.f_bfree  * dsv.f_frsize;
        avail_bytes += (uint64_t)dsv.f_bavail  * dsv.f_frsize;
        files       += dsv.f_files;
        ffree       += dsv.f_ffree;
        favail      += dsv.f_favail;
        if (dsv.f_frsize > bsize)
            bsize = dsv.f_frsize;
    }

    sv->f_bsize   = bsize;
    sv->f_frsize  = bsize;
    sv->f_blocks  = bsize ? total_bytes / bsize : 0;
    sv->f_bfree   = bsize ? free_bytes  / bsize : 0;
    sv->f_bavail  = bsize ? avail_bytes / bsize : 0;
    sv->f_files   = files;
    sv->f_ffree   = ffree;
    sv->f_favail  = favail;
    sv->f_namemax = NAME_MAX;
    return 0;
}

/*--------------------------------------------------------------------
 * utimens — files and directories
 *------------------------------------------------------------------*/
static int lr_utimens(const char *path, const struct timespec ts[2],
                      struct fuse_file_info *fi)
{
    (void)fi;
    lr_state *s = g_state;

    pthread_rwlock_wrlock(&s->state_lock);

    lr_file *f = state_find_file(s, path);
    if (f) {
        if (state_drive_absent(s, f->drive_idx)) {
            pthread_rwlock_unlock(&s->state_lock);
            return -EROFS;
        }
        char real[PATH_MAX];
        snprintf(real, sizeof(real), "%s", f->real_path);
        int rc = dc_utimens(s, f->drive_idx, real, ts);
        if (rc == 0) {
            struct stat st;
            if (dc_lstat(s, f->drive_idx, real, &st) == 0) {
                f->mtime_sec  = st.st_mtim.tv_sec;
                f->mtime_nsec = st.st_mtim.tv_nsec;
            }
            f->change_seq++;
            intent_log_file(s, f);
        }
        int saved = errno;
        pthread_rwlock_unlock(&s->state_lock);
        return rc ? -saved : 0;
    }

    /* Symlink: update mtime in-memory */
    {
        lr_symlink *sl = state_find_symlink(s, path);
        if (sl) {
            set_mtime(&sl->mtime_sec, &sl->mtime_nsec, &ts[1]);
            intent_log_symlink(s, sl);
            pthread_rwlock_unlock(&s->state_lock);
            return 0;
        }
    }

    /* Directory: apply to every drive that has it, update dir_table */
    if (is_any_dir(s, path)) {
        lr_dir *d = dir_get_or_create(s, path);
        unsigned count = s->drive_count;
        int ret = -ENOENT;
        for (unsigned i = 0; i < count; i++) {
            char real[PATH_MAX];
            if (state_drive_absent(s, i))
                continue;
            real_path_on_drive(s, i, path, real, sizeof(real));
            struct stat st;
            if (dc_lstat(s, i, real, &st) == 0 && S_ISDIR(st.st_mode)) {
                if (dc_utimens(s, i, real, ts) == 0) {
                    ret = 0;
                    if (d && dc_lstat(s, i, real, &st) == 0) {
                        d->mtime_sec  = st.st_mtim.tv_sec;
                        d->mtime_nsec = st.st_mtim.tv_nsec;
                    }
                } else if (ret == -ENOENT) {
                    ret = -errno;
                }
            }
        }
        /* No backing directory anywhere (virtual, or only a record): the
         * record keeps the time. */
        if (ret == -ENOENT) {
            if (d)
                set_mtime(&d->mtime_sec, &d->mtime_nsec, &ts[1]);
            ret = 0;
        }
        if (d)
            intent_log_dir(s, d);
        pthread_rwlock_unlock(&s->state_lock);
        return ret;
    }

    pthread_rwlock_unlock(&s->state_lock);
    return -ENOENT;
}

/*--------------------------------------------------------------------
 * chmod — files and directories
 *------------------------------------------------------------------*/
static int lr_chmod(const char *path, mode_t mode,
                    struct fuse_file_info *fi)
{
    (void)fi;
    lr_state *s = g_state;

    pthread_rwlock_wrlock(&s->state_lock);

    lr_file *f = state_find_file(s, path);
    if (f) {
        if (state_drive_absent(s, f->drive_idx)) {
            pthread_rwlock_unlock(&s->state_lock);
            return -EROFS;
        }
        char real[PATH_MAX];
        snprintf(real, sizeof(real), "%s", f->real_path);
        int rc = dc_chmod(s, f->drive_idx, real, real_file_mode(mode));
        int saved = errno;
        if (rc == 0) {
            f->mode = (f->mode & ~(mode_t)07777) | (mode & 07777);
            f->change_seq++;
            intent_log_file(s, f);
        }
        pthread_rwlock_unlock(&s->state_lock);
        return rc ? -saved : 0;
    }

    /* Symlink: chmod has no meaning; accept silently */
    if (state_find_symlink(s, path)) {
        pthread_rwlock_unlock(&s->state_lock);
        return 0;
    }

    /* Directory: apply to every drive that has it, update dir_table.  The
     * record is made (or changed) only once the change has been made: a
     * refused one leaves no trace. */
    if (is_any_dir(s, path)) {
        unsigned count = s->drive_count;
        int ret = -ENOENT;
        for (unsigned i = 0; i < count; i++) {
            char real[PATH_MAX];
            if (state_drive_absent(s, i))
                continue;
            real_path_on_drive(s, i, path, real, sizeof(real));
            struct stat st;
            if (dc_lstat(s, i, real, &st) == 0 && S_ISDIR(st.st_mode)) {
                if (dc_chmod(s, i, real, real_dir_mode(mode)) == 0)
                    ret = 0;
                else if (ret == -ENOENT)
                    ret = -errno;
            }
        }
        if (ret == -ENOENT)     /* no backing directory: the record is it */
            ret = 0;
        lr_dir *d = ret == 0 ? dir_get_or_create(s, path) : NULL;
        if (d) {
            d->mode = (d->mode & ~(mode_t)07777) | (mode & 07777);
            intent_log_dir(s, d);
        }
        pthread_rwlock_unlock(&s->state_lock);
        return ret;
    }

    pthread_rwlock_unlock(&s->state_lock);
    return -ENOENT;
}

/*--------------------------------------------------------------------
 * chown — files and directories
 *------------------------------------------------------------------*/
static int lr_chown(const char *path, uid_t uid, gid_t gid,
                    struct fuse_file_info *fi)
{
    (void)fi;
    lr_state *s = g_state;

    pthread_rwlock_wrlock(&s->state_lock);

    lr_file *f = state_find_file(s, path);
    if (f) {
        if (state_drive_absent(s, f->drive_idx)) {
            pthread_rwlock_unlock(&s->state_lock);
            return -EROFS;
        }
        char real[PATH_MAX];
        snprintf(real, sizeof(real), "%s", f->real_path);
        int rc = dc_lchown(s, f->drive_idx, real, uid, gid);
        int saved = errno;
        if (rc == 0) {
            if (uid != (uid_t)-1) f->uid = uid;
            if (gid != (gid_t)-1) f->gid = gid;
            /* A change of owner clears setuid/setgid on the real file */
            struct stat st;
            if (dc_lstat(s, f->drive_idx, real, &st) == 0)
                f->mode = (f->mode & ~(mode_t)(S_ISUID | S_ISGID)) |
                          (st.st_mode & (S_ISUID | S_ISGID));
            f->change_seq++;
            intent_log_file(s, f);
        }
        pthread_rwlock_unlock(&s->state_lock);
        return rc ? -saved : 0;
    }

    /* Symlink: update uid/gid in-memory */
    {
        lr_symlink *sl = state_find_symlink(s, path);
        if (sl) {
            if (uid != (uid_t)-1) sl->uid = uid;
            if (gid != (gid_t)-1) sl->gid = gid;
            intent_log_symlink(s, sl);
            pthread_rwlock_unlock(&s->state_lock);
            return 0;
        }
    }

    /* Directory: apply to every drive that has it, update dir_table (only
     * once the change has been made, as for chmod). */
    if (is_any_dir(s, path)) {
        unsigned count = s->drive_count;
        int ret = -ENOENT;
        for (unsigned i = 0; i < count; i++) {
            char real[PATH_MAX];
            if (state_drive_absent(s, i))
                continue;
            real_path_on_drive(s, i, path, real, sizeof(real));
            struct stat st;
            if (dc_lstat(s, i, real, &st) == 0 && S_ISDIR(st.st_mode)) {
                if (dc_lchown(s, i, real, uid, gid) == 0)
                    ret = 0;
                else if (ret == -ENOENT)
                    ret = -errno;
            }
        }
        if (ret == -ENOENT)     /* no backing directory: the record is it */
            ret = 0;
        lr_dir *d = ret == 0 ? dir_get_or_create(s, path) : NULL;
        if (d) {
            if (uid != (uid_t)-1) d->uid = uid;
            if (gid != (gid_t)-1) d->gid = gid;
            intent_log_dir(s, d);
        }
        pthread_rwlock_unlock(&s->state_lock);
        return ret;
    }

    pthread_rwlock_unlock(&s->state_lock);
    return -ENOENT;
}

/*--------------------------------------------------------------------
 * flush / fsync
 *------------------------------------------------------------------*/
/* Called at each close(2) of the file.  Parity is not flushed here (fsync
 * does that), but an error the backing filesystem reports only at close
 * (NFS, quotas, delayed allocation: ENOSPC, EDQUOT, EIO) reaches the
 * program: closing a duplicate of the real descriptor reports it. */
static int lr_flush(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    lr_fh_t *fh = (lr_fh_t *)(uintptr_t)fi->fh;
    int fd = fh ? __atomic_load_n(&fh->fd, __ATOMIC_ACQUIRE) : -1;
    if (fd < 0 || !fh->writer)
        return 0;
    int d = dup(fd);
    if (d < 0)
        return -errno;
    return close(d) != 0 ? -errno : 0;
}

static int lr_fsync(const char *path, int datasync,
                    struct fuse_file_info *fi)
{
    (void)path;
    lr_fh_t  *fh = (lr_fh_t *)(uintptr_t)fi->fh;
    lr_state *s  = g_state;
    (void)datasync;

    int fd = handle_fd(s, fh);
    if (fd < 0)
        return -EIO;

    /* Sync the real file data first */
    if (fdatasync(fd) != 0)
        return -errno;

    /* Then the record of the file: that it exists, under this name, with
     * this size and these positions. */
    pthread_rwlock_rdlock(&s->state_lock);
    if (!fh->file->unlinked)
        intent_log_file(s, fh->file);
    pthread_rwlock_unlock(&s->state_lock);
    if (intent_sync(s) != 0)
        return -EIO;

    /* Then bring parity up to date, so the caller's durability guarantee
     * covers it too.  Writes have already marked what they changed; nothing
     * is marked here, since recomputing parity that is current gains nothing
     * and, while another drive is missing, cannot be done at all. */
    if (s->journal)
        journal_flush(s->journal);

    return 0;
}

/*
 * fsync on a directory: what an application calls after renaming a file
 * into place, to make the new name durable.  The names live in the backing
 * directories and in the intent log; sync both.
 */
static int lr_fsyncdir(const char *path, int datasync,
                       struct fuse_file_info *fi)
{
    (void)datasync; (void)fi;
    lr_state *s = g_state;
    int err = 0;

    if (!path)      /* removed while open: nothing left to sync but the log */
        return intent_sync(s) != 0 ? -EIO : 0;

    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        if (state_drive_absent(s, i))
            continue;
        real_path_on_drive(s, i, path, real, sizeof(real));
        int fd = dc_open(s, i, real, O_RDONLY | O_DIRECTORY, 0);
        if (fd < 0)
            continue;       /* not on this drive, or the drive is away */
        if (dc_fsync(s, i, fd) != 0 && !err)
            err = errno;
        /* In place: closing a directory writes nothing back, so it does not
         * wait on the drive (a late fsync holds its own reference). */
        close(fd);
    }
    if (intent_sync(s) != 0)
        return -EIO;
    return err ? -err : 0;
}

/*--------------------------------------------------------------------
 * write
 *------------------------------------------------------------------*/
static int lr_write2(const char *path, const char *buf, size_t size,
                     off_t offset, struct fuse_file_info *fi)
{
    (void)path;
    lr_fh_t *fh = (lr_fh_t *)(uintptr_t)fi->fh;

    if (fh->fd < 0)
        return -EIO;

    lr_state *s = g_state;

    /* Shared with other writers, exclusive against recovery: until the
     * positions below are marked dirty, parity describes the old data, and a
     * recovery decoding another drive's block with the new data would get
     * garbage without knowing it. */
    pthread_rwlock_rdlock(&s->write_lock);

    ssize_t n = pwrite(fh->fd, buf, size, offset);
    if (n < 0) {
        int saved = errno;
        pthread_rwlock_unlock(&s->write_lock);
        return -saved;
    }

    int64_t new_end = (int64_t)(offset + n);

    /* An open with O_TRUNC (which truncates and bumps change_seq under
     * state_lock) may have cut the file since the pwrite: the real size,
     * not the end of this write, is what the record may grow to.  The
     * fstat is made before state_lock is taken (a drive that hangs then
     * holds up this write only), and again under it, through the drive's
     * pool, only if the file changed in between. */
    pthread_rwlock_rdlock(&s->state_lock);
    uint32_t seq0 = fh->file->change_seq;
    pthread_rwlock_unlock(&s->state_lock);
    struct stat wst;
    int have_st = fstat(fh->fd, &wst) == 0;

    pthread_rwlock_wrlock(&s->state_lock);
    lr_file *f = fh->file;
    if (f->change_seq != seq0)
        have_st = dc_fstat(s, f->drive_idx, fh->fd, &wst) == 0;
    if (have_st && wst.st_size < new_end)
        new_end = wst.st_size;
    f->change_seq++;
    drop_suid_sgid(f, fh->fd);
    if (!f->unlinked) {   /* an unlinked file has no metadata or parity to maintain */
        uint32_t bs         = s->cfg.block_size;
        uint32_t old_blocks = f->block_count;
        uint32_t old_pos    = f->parity_pos_start;
        uint64_t new_blocks = blocks_for_size64(
                (uint64_t)(new_end > f->size ? new_end : f->size), bs);
        uint32_t dirty_start = 0, dirty_count = 0;

        if (new_blocks > old_blocks) {
            int grc = file_grow_positions(s, f, new_blocks,
                                          &dirty_start, &dirty_count);
            if (grc != 0) {
                /* No positions for the new end.  Keep only what the
                 * positions the file has can cover: the real file is cut
                 * back to that, and the write reports the bytes before it
                 * (a short write), or the error if there are none. */
                int64_t keep = (int64_t)old_blocks * bs;
                if (keep < f->size)
                    keep = f->size;
                if (new_end > keep) {
                    if (dc_ftruncate(s, f->drive_idx, fh->fd, keep) != 0)
                        fprintf(stderr, "liveraid: %s: cannot cut back a "
                                        "write that found no parity "
                                        "positions: %s\n", f->vpath,
                                strerror(errno));
                    new_end = keep;
                }
                if (offset >= keep) {
                    pthread_rwlock_unlock(&s->state_lock);
                    pthread_rwlock_unlock(&s->write_lock);
                    return grc;
                }
                if ((int64_t)offset + n > keep)
                    n = (ssize_t)(keep - offset);
            }
        }

        if (new_end > f->size)
            f->size = new_end;

        /* Which positions a file holds must survive a crash: without it
         * the next mount would hand them to another file while parity still
         * carries this one's data.  Size changes inside the last block are
         * left to fsync, close and the size check at recovery. */
        if (f->block_count != old_blocks || f->parity_pos_start != old_pos)
            intent_log_file(s, f);

        if (f->block_count > 0 && s->journal && n > 0) {
            if (dirty_count > 0)
                journal_mark_dirty_range(s->journal, f->drive_idx, dirty_start,
                                         dirty_count);

            uint64_t first_blk = (uint64_t)offset / bs;
            uint64_t last_blk  = ((uint64_t)offset + (uint64_t)n - 1) / bs;
            if (last_blk >= f->block_count)
                last_blk = f->block_count - 1;
            if (first_blk <= last_blk)
                journal_mark_dirty_range(s->journal, f->drive_idx,
                                         f->parity_pos_start + (uint32_t)first_blk,
                                         (uint32_t)(last_blk - first_blk + 1));
        }
    }
    pthread_rwlock_unlock(&s->state_lock);
    pthread_rwlock_unlock(&s->write_lock);

    return (int)n;
}

/*--------------------------------------------------------------------
 * destroy
 *------------------------------------------------------------------*/
/* The session, for the signal handler; NULL before lr_init and once the
 * shutdown has begun. */
static struct fuse_session *volatile g_session;
static struct fuse *g_fuse;     /* atomic; NULL from shutdown on */
static volatile sig_atomic_t g_exit_requested;
volatile sig_atomic_t lr_start_failed;
int lr_exit_status;
static volatile sig_atomic_t g_shutting_down;

/*
 * Called from the SIGTERM/SIGINT/SIGHUP handler.  Async-signal-safe.
 *
 * While serving: ask the FUSE loop to end; the shutdown then runs on the
 * main thread.  During the shutdown: nothing, it must not be cut short
 * (the content file is saved before anything that can take long).  Before
 * the filesystem is up: remembered, and acted on when it comes up; a second
 * signal ends the process, which has nothing to save yet.
 */
void lr_request_exit(int sig)
{
    if (g_shutting_down)
        return;
    struct fuse_session *se = g_session;
    if (se) {
        fuse_session_exit(se);
        return;
    }
    if (g_exit_requested)
        _exit(128 + sig);
    g_exit_requested = 1;
}

/*
 * Orderly shutdown, once the filesystem is no longer serving requests.
 *
 * The content file and the bitmap are saved first.  Bringing parity up to
 * date comes after, because it can take as long as the slowest drive likes:
 * if the process is killed while that runs, what is on disk is still the
 * final namespace plus a bitmap of the positions parity has yet to catch up
 * on, and the next mount finishes the job.
 */
void lr_shutdown(lr_state *s)
{
    if (!s || s->metadata_saved)
        return;

    g_shutting_down = 1;
    g_session       = NULL;
    /* No more cache drops: the session goes away once this returns, while
     * the final drain can still restore a block. */
    __atomic_store_n(&g_fuse, NULL, __ATOMIC_RELEASE);

    /* `fusermount3 -u` has already returned.  Whoever starts next (a new
     * mount, an offline rebuild) must wait for the saves below. */
    lr_lock_set_stopping(s->lock_fd);

    /* Checkpoint: bitmap, content file, and the intent log cut back. */
    uint32_t valid_saved = s->parity_valid;
    int save_rc = journal_checkpoint(s);

    /* Stop the control server: cuts off its client and makes a running
     * rebuild or scrub give up. */
    if (s->ctrl) {
        ctrl_stop(s->ctrl);
        free(s->ctrl);
        s->ctrl = NULL;
    }

    uint32_t unprotected = 0, parked = 0;
    if (s->journal) {
        journal_flush(s->journal);
        unprotected = journal_unprotected_count(s->journal);
        lr_journal_status js;
        journal_status(s->journal, &js);
        parked = js.parked;
        journal_done(s->journal);   /* saves the bitmap file */
        free(s->journal);
        s->journal = NULL;
    }

    /* Nothing else can have changed since the checkpoint, except which
     * parity levels are in use (a level can fail, or finish being written,
     * during the final drain) and a first save that did not reach disk. */
    if (save_rc < 0 || s->parity_valid != valid_saved)
        save_rc = metadata_save(s);
    if (save_rc < 0)
        fprintf(stderr, "liveraid: ERROR: the content file could not be "
                        "saved at unmount; the changes since the last save "
                        "are in the intent log and will be replayed at the "
                        "next mount\n");

    /* The exit status says whether the array was left in good order: an
     * unmount that leaves data without current parity, or no saved content
     * file, is not one a service manager should take as a success. */
    if (save_rc < 0 || unprotected > 0 || parked) {
        char why[160];
        if (save_rc < 0)
            snprintf(why, sizeof(why), "the content file was not saved");
        else if (unprotected > 0)
            snprintf(why, sizeof(why), "parity is out of date at %u "
                     "position(s)", unprotected);
        else
            snprintf(why, sizeof(why), "parity writes failed and a level was "
                     "taken out of use");
        fprintf(stderr, "liveraid: exiting with status %d: %s\n",
                LR_EXIT_DEGRADED, why);
        lr_exit_status = LR_EXIT_DEGRADED;
    }
    s->metadata_saved = 1;

    /* A clean shutdown leaves no log behind; its absence is how the next
     * mount knows.  If the save failed the log is all there is: keep it. */
    intent_close(s, save_rc >= 0);

    if (s->parity) {
        parity_close(s->parity);
        free(s->parity);
        s->parity = NULL;
    }
}

static void lr_destroy(void *private_data)
{
    (void)private_data;
    lr_shutdown(g_state);
}

/*--------------------------------------------------------------------
 * xattr
 *
 * Files: delegated to the real file. Extended attributes are not in the
 * content file, so a file whose drive is missing reads as having none.
 *
 * Symlinks exist only in the content file and carry no attributes.
 *
 * Directories can have a backing directory on several drives. Their
 * attributes are the union over those directories: set and remove apply
 * to every one of them, and a backing directory created later starts
 * with a copy (make_backing_dir).
 *------------------------------------------------------------------*/

/* Does this errno mean the real file is unavailable (drive missing)? */
/* Real path of vpath's backing directory on a drive; 0 if it has none. */
static int backing_dir(lr_state *s, unsigned drive_idx, const char *vpath,
                       char *real, size_t real_sz)
{
    struct stat st;
    if (state_drive_absent(s, drive_idx))
        return 0;
    real_path_on_drive(s, drive_idx, vpath, real, real_sz);
    return dc_lstat(s, drive_idx, real, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Result of trying to change an attribute of a symlink: the kernel refuses
 * user.* on symlinks, and there is nowhere to store the other namespaces. */
static int symlink_xattr_refusal(const char *name)
{
    return strncmp(name, "user.", 5) == 0 ? -EPERM : -EOPNOTSUPP;
}

/* A backing directory on a filesystem without extended attributes holds
 * none: the drives that have them answer for the directory. */
static int xattr_unsupported(int e)
{
    return e == ENOTSUP || e == EOPNOTSUPP;
}

static int dir_getxattr(lr_state *s, const char *path, const char *name,
                        char *value, size_t size)
{
    int seen = 0, unsupported = 0;
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        if (!backing_dir(s, i, path, real, sizeof(real)))
            continue;
        seen++;
        ssize_t res = dc_lgetxattr(s, i, real, name, value, size);
        if (res >= 0)
            return (int)res;
        if (xattr_unsupported(errno))
            unsupported++;
        else if (errno != ENODATA)
            return -errno;
    }
    return seen > 0 && unsupported == seen ? -ENOTSUP : -ENODATA;
}

/* Is name one of the NUL-terminated names in list[0..len)? */
static int xattr_name_listed(const char *list, size_t len, const char *name)
{
    for (const char *p = list; p < list + len; p += strlen(p) + 1)
        if (strcmp(p, name) == 0)
            return 1;
    return 0;
}

static int dir_listxattr(lr_state *s, const char *path, char *list, size_t size)
{
    char  *all = NULL;      /* names seen so far, each NUL-terminated */
    size_t all_len = 0;
    int    ret = 0;

    for (unsigned i = 0; i < s->drive_count && ret == 0; i++) {
        char real[PATH_MAX];
        if (!backing_dir(s, i, path, real, sizeof(real)))
            continue;
        ssize_t len = dc_llistxattr(s, i, real, NULL, 0);
        if (len == 0 || (len < 0 && xattr_unsupported(errno)))
            continue;
        if (len < 0) {
            ret = -errno;
            break;
        }
        char *names = malloc((size_t)len);
        char *grown = realloc(all, all_len + (size_t)len);
        if (grown)
            all = grown;
        if (!names || !grown) {
            free(names);
            ret = -ENOMEM;
            break;
        }
        len = dc_llistxattr(s, i, real, names, (size_t)len);
        if (len < 0)
            ret = -errno;
        for (char *n = names; n < names + len; n += strlen(n) + 1) {
            if (xattr_name_listed(all, all_len, n))
                continue;
            memcpy(all + all_len, n, strlen(n) + 1);
            all_len += strlen(n) + 1;
        }
        free(names);
    }

    if (ret == 0) {
        if (size == 0)
            ret = (int)all_len;         /* size query */
        else if (all_len > size)
            ret = -ERANGE;
        else {
            if (all_len)
                memcpy(list, all, all_len);
            ret = (int)all_len;
        }
    }
    free(all);
    return ret;
}

/* Caller holds state_lock (wrlock), so the backing directories change
 * together. Stops at the first drive that refuses. */
static int dir_setxattr(lr_state *s, const char *path, const char *name,
                        const char *value, size_t size, int flags)
{
    if (flags & (XATTR_CREATE | XATTR_REPLACE)) {
        int present = dir_getxattr(s, path, name, NULL, 0) >= 0;
        if (present && (flags & XATTR_CREATE))
            return -EEXIST;
        if (!present && (flags & XATTR_REPLACE))
            return -ENODATA;
    }

    int ret = -ENOENT;      /* no backing directory on any drive */
    int unsupported = 0;
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        if (!backing_dir(s, i, path, real, sizeof(real)))
            continue;
        if (dc_lsetxattr(s, i, real, name, value, size, 0) != 0) {
            if (!xattr_unsupported(errno))
                return -errno;
            unsupported++;      /* kept on the drives that can */
            continue;
        }
        ret = 0;
    }
    if (ret == -ENOENT && unsupported > 0)
        ret = -ENOTSUP;
    return ret;
}

/* Caller holds state_lock (wrlock). */
static int dir_removexattr(lr_state *s, const char *path, const char *name)
{
    int ret = -ENOENT;      /* no backing directory on any drive */
    int seen = 0, unsupported = 0;
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        if (!backing_dir(s, i, path, real, sizeof(real)))
            continue;
        seen++;
        if (dc_lremovexattr(s, i, real, name) == 0)
            ret = 0;
        else if (xattr_unsupported(errno))
            unsupported++;
        else if (errno != ENODATA)
            return -errno;
        else if (ret == -ENOENT)
            ret = -ENODATA;
    }
    if (ret == -ENOENT && seen > 0)
        ret = unsupported == seen ? -ENOTSUP : -ENODATA;
    return ret;
}

/*
 * What path names, for the xattr getters: the records are read under
 * state_lock, and the drives are asked only after it is released.  For a
 * file, *real is its real path (heap), or NULL when its drive is missing,
 * and *drive its drive.  Returns PK_* or -ENOMEM.
 */
enum { PK_NONE, PK_FILE, PK_SYMLINK, PK_DIR };
static int path_kind(lr_state *s, const char *path, char **real,
                     unsigned *drive)
{
    *real = NULL;
    pthread_rwlock_rdlock(&s->state_lock);
    lr_file *f = state_find_file(s, path);
    if (f) {
        int oom = 0;
        *drive = f->drive_idx;
        if (!state_drive_absent(s, f->drive_idx))
            oom = !(*real = strdup(f->real_path));
        pthread_rwlock_unlock(&s->state_lock);
        return oom ? -ENOMEM : PK_FILE;
    }
    if (state_find_symlink(s, path)) {
        pthread_rwlock_unlock(&s->state_lock);
        return PK_SYMLINK;
    }
    int dir = strcmp(path, "/") == 0 || state_find_dir(s, path) ||
              dir_has_entries(s, path);
    pthread_rwlock_unlock(&s->state_lock);
    return dir || backing_dir_stat(s, path, NULL) ? PK_DIR : PK_NONE;
}

static int lr_getxattr(const char *path, const char *name,
                       char *value, size_t size)
{
    lr_state *s = g_state;
    char    *real;
    unsigned d = 0;
    int      ret;

    switch (path_kind(s, path, &real, &d)) {
    case PK_FILE: {
        ssize_t res = real ? dc_lgetxattr(s, d, real, name, value, size) : -1;
        if (res >= 0)
            ret = (int)res;
        else
            ret = !real || backing_unavailable(errno) ? -ENODATA : -errno;
        break;
    }
    case PK_SYMLINK: ret = -ENODATA;                                  break;
    case PK_DIR:     ret = dir_getxattr(s, path, name, value, size);  break;
    case PK_NONE:    ret = -ENOENT;                                   break;
    default:         ret = -ENOMEM;                                   break;
    }
    free(real);
    return ret;
}

static int lr_listxattr(const char *path, char *list, size_t size)
{
    lr_state *s = g_state;
    char    *real;
    unsigned d = 0;
    int      ret;

    switch (path_kind(s, path, &real, &d)) {
    case PK_FILE: {
        ssize_t res = real ? dc_llistxattr(s, d, real, list, size) : -1;
        if (res >= 0)
            ret = (int)res;
        else
            ret = !real || backing_unavailable(errno) ? 0 : -errno;
        break;
    }
    case PK_SYMLINK: ret = 0;                                    break;
    case PK_DIR:     ret = dir_listxattr(s, path, list, size);   break;
    case PK_NONE:    ret = -ENOENT;                              break;
    default:         ret = -ENOMEM;                              break;
    }
    free(real);
    return ret;
}

static int lr_setxattr(const char *path, const char *name,
                       const char *value, size_t size, int flags)
{
    lr_state *s = g_state;
    int ret;

    pthread_rwlock_wrlock(&s->state_lock);
    lr_file *f = state_find_file(s, path);
    if (f)
        ret = dc_lsetxattr(s, f->drive_idx, f->real_path, name, value, size,
                           flags) ? -errno : 0;
    else if (state_find_symlink(s, path))
        ret = symlink_xattr_refusal(name);
    else if (is_any_dir(s, path))
        ret = dir_setxattr(s, path, name, value, size, flags);
    else
        ret = -ENOENT;
    pthread_rwlock_unlock(&s->state_lock);
    return ret;
}

static int lr_removexattr(const char *path, const char *name)
{
    lr_state *s = g_state;
    int ret;

    pthread_rwlock_wrlock(&s->state_lock);
    lr_file *f = state_find_file(s, path);
    if (f)
        ret = dc_lremovexattr(s, f->drive_idx, f->real_path, name) ? -errno : 0;
    else if (state_find_symlink(s, path))
        ret = symlink_xattr_refusal(name);
    else if (is_any_dir(s, path))
        ret = dir_removexattr(s, path, name);
    else
        ret = -ENOENT;
    pthread_rwlock_unlock(&s->state_lock);
    return ret;
}

/*--------------------------------------------------------------------
 * init
 *------------------------------------------------------------------*/

/* A block of the file was restored from parity under the kernel's cache of
 * it (parity.c): have the kernel drop what it holds, so reads see the
 * restored bytes.  A file the kernel has not looked up holds nothing. */

static void invalidate_restored(lr_state *s, const char *vpath)
{
    (void)s;
    struct fuse *f = __atomic_load_n(&g_fuse, __ATOMIC_ACQUIRE);
    if (f)
        fuse_invalidate_path(f, vpath);
}

static void *lr_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    lr_state *s = g_state;

    /* st_ino and d_ino are the records' numbers, which stay with a file
     * across renames and remounts (see LR_INO_ROOT), not libfuse's node
     * IDs, which are handed out in lookup order. */
    cfg->use_ino = 1;

    /* From here on there is state worth saving at exit, and the process is
     * the one that will serve (the pid in the lock file was the parent's if
     * libfuse forked into the background). */
    s->mounted = 1;
    lr_lock_set_running(s->lock_fd);
    {
        struct fuse_context *ctx = fuse_get_context();
        if (ctx && ctx->fuse) {
            __atomic_store_n(&g_fuse, ctx->fuse, __ATOMIC_RELEASE);
            s->on_restore = invalidate_restored;
            g_session = fuse_get_session(ctx->fuse);
            if (g_exit_requested && g_session)
                fuse_session_exit(g_session);
        }
    }

    /* Threads start here rather than in main(): by now libfuse has forked
     * into the background (unless -f was given), and a thread created before
     * that fork would exist only in the parent that has since exited.
     * In the background stderr is /dev/null: send it to syslog instead. */
    if (lr_log_to_syslog() < 0)
        fprintf(stderr, "liveraid: warning: cannot send messages to syslog\n");
    /* The drives' call pools (their threads start with the first call). */
    if (s->cfg.drive_timeout_s > 0 && dcall_init(s) != 0)
        fprintf(stderr, "liveraid: warning: out of memory for the drive call "
                        "pools: calls into the drives are made without a time "
                        "limit\n");
    if (s->journal)
        journal_serve_signals(s->journal);
    if (s->journal && journal_start(s->journal) != 0) {
        /* Without the worker no parity is updated and nothing is saved
         * until unmount: every write would silently leave the array
         * unprotected.  Unmount again at once. */
        fprintf(stderr, "liveraid: cannot start the journal worker: %s.  "
                        "Unmounting.\n", strerror(errno));
        lr_start_failed = 1;
        if (g_session)
            fuse_session_exit(g_session);
        else
            fuse_exit(fuse_get_context()->fuse);
    }
    if (s->ctrl && ctrl_start(s->ctrl) != 0) {
        fprintf(stderr, "liveraid: warning: could not start the control "
                        "thread, live rebuild unavailable\n");
        ctrl_stop(s->ctrl);
        free(s->ctrl);
        s->ctrl = NULL;
    }

    /* Once getxattr is implemented the kernel asks for security.capability
     * before every write, to learn whether the write must drop privileges.
     * Taking that duty on (see drop_suid_sgid) lets it ask once per file. */
#ifdef FUSE_CAP_HANDLE_KILLPRIV_V2
#if FUSE_VERSION >= FUSE_MAKE_VERSION(3, 17)
    fuse_set_feature_flag(conn, FUSE_CAP_HANDLE_KILLPRIV_V2);
#else
    if (conn->capable & FUSE_CAP_HANDLE_KILLPRIV_V2)
        conn->want |= FUSE_CAP_HANDLE_KILLPRIV_V2;
#endif
#else
    (void)conn;
#endif
    return NULL;
}

const struct fuse_operations lr_fuse_ops = {
    .init     = lr_init,
    .getattr  = lr_getattr,
    .readdir  = lr_readdir,
    .open     = lr_open,
    .release  = lr_release,
    .read     = lr_read,
    .write    = lr_write2,
    .create   = lr_create,
    .unlink   = lr_unlink,
    .rename   = lr_rename,
    .symlink  = lr_do_symlink,
    .readlink = lr_readlink,
    .mkdir    = lr_mkdir,
    .rmdir    = lr_rmdir,
    .truncate = lr_truncate,
    .statfs   = lr_statfs,
    .utimens  = lr_utimens,
    .chmod    = lr_chmod,
    .chown    = lr_chown,
    .flush       = lr_flush,
    .fsync       = lr_fsync,
    .fsyncdir    = lr_fsyncdir,
    .getxattr    = lr_getxattr,
    .listxattr   = lr_listxattr,
    .setxattr    = lr_setxattr,
    .removexattr = lr_removexattr,
    .destroy     = lr_destroy,
};
