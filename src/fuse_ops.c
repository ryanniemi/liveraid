#define FUSE_USE_VERSION 35
#include <fuse.h>

#include "fuse_ops.h"
#include "state.h"
#include "metadata.h"
#include "journal.h"
#include "parity.h"
#include "ctrl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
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
    int      fd;    /* real file descriptor, or -1 for dead-drive opens */
    lr_file *file;  /* record this handle refers to; kept alive by open_count.
                     * A pointer rather than a vpath, so the handle follows the
                     * file across renames. */
} lr_fh_t;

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
        free(f);
}

/* Drop one open-handle reference.  Caller holds state_lock for writing. */
static void file_put(lr_file *f)
{
    if (f->open_count > 0)
        f->open_count--;
    if (f->open_count == 0 && f->unlinked)
        free(f);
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

    lr_hash_remove(&s->file_table, &f->vpath_node);
    lr_list_remove(&s->file_list, &f->list_node);
    if (f->block_count > 0) {
        if (s->journal)
            journal_mark_dirty_range(s->journal,
                                     f->parity_pos_start, f->block_count);
        free_positions(&s->drives[drive_idx].pos_alloc,
                       f->parity_pos_start, f->block_count);
    }
    state_rebuild_pos_index(s, drive_idx);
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
    if (fd >= 0) {
        if (fchmod(fd, perms) != 0 && fstat(fd, &st) == 0)
            perms = st.st_mode & 07777;
    } else {
        if (chmod(f->real_path, perms) != 0 && lstat(f->real_path, &st) == 0)
            perms = st.st_mode & 07777;
    }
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
            journal_mark_dirty_range(s->journal,
                                     f->parity_pos_start, f->block_count);
        free_positions(&s->drives[f->drive_idx].pos_alloc,
                       f->parity_pos_start, f->block_count);
        f->block_count = 0;
        state_rebuild_pos_index(s, f->drive_idx);
    }
    f->size = 0;
    drop_suid_sgid(f, fd);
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
    if (rel[0] == '\0')
        snprintf(real, real_sz, "%s", s->drives[drive_idx].dir);
    else
        snprintf(real, real_sz, "%s%s", s->drives[drive_idx].dir, rel);
}

/*--------------------------------------------------------------------
 * Helper: is vpath a directory prefix for any known file?
 * Caller must hold state_lock.
 *------------------------------------------------------------------*/
static int is_virtual_dir(lr_state *s, const char *vpath)
{
    if (strcmp(vpath, "/") == 0)
        return 1;

    size_t vlen = strlen(vpath);
    lr_list_node *node = lr_list_head(&s->file_list);
    while (node) {
        lr_file *f = (lr_file *)node->data;
        if (strncmp(f->vpath, vpath, vlen) == 0) {
            char c = f->vpath[vlen];
            if (c == '/' || c == '\0')
                return 1;
        }
        node = node->next;
    }
    return 0;
}

/*--------------------------------------------------------------------
 * Helper: is vpath a directory — either a virtual prefix or an actual
 * directory present on at least one data drive (covers empty dirs).
 * Caller must hold state_lock.
 *------------------------------------------------------------------*/
static int is_any_dir(lr_state *s, const char *vpath)
{
    if (is_virtual_dir(s, vpath))
        return 1;
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        real_path_on_drive(s, i, vpath, real, sizeof(real));
        struct stat st;
        if (lstat(real, &st) == 0 && S_ISDIR(st.st_mode))
            return 1;
    }
    return 0;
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

    d = calloc(1, sizeof(lr_dir));
    if (!d)
        return NULL;

    snprintf(d->vpath, PATH_MAX, "%s", path);

    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        real_path_on_drive(s, i, path, real, sizeof(real));
        struct stat st;
        if (lstat(real, &st) == 0 && S_ISDIR(st.st_mode)) {
            d->mode       = st.st_mode;
            d->uid        = st.st_uid;
            d->gid        = st.st_gid;
            d->mtime_sec  = st.st_mtim.tv_sec;
            d->mtime_nsec = st.st_mtim.tv_nsec;
            break;
        }
    }
    if (!d->mode)
        d->mode = S_IFDIR | 0755;

    state_insert_dir(s, d);
    return d;
}

/*--------------------------------------------------------------------
 * Helper: copy every extended attribute of directory src to directory dst.
 * Best effort: an attribute that cannot be read or written is skipped.
 *------------------------------------------------------------------*/
static void copy_dir_xattrs(const char *src, const char *dst)
{
    ssize_t len = llistxattr(src, NULL, 0);
    if (len <= 0)
        return;
    char *names = malloc((size_t)len);
    if (!names)
        return;
    len = llistxattr(src, names, (size_t)len);

    for (char *n = names; len > 0 && n < names + len; n += strlen(n) + 1) {
        ssize_t vlen = lgetxattr(src, n, NULL, 0);
        if (vlen < 0)
            continue;
        char *val = malloc(vlen ? (size_t)vlen : 1);
        if (!val)
            break;
        vlen = lgetxattr(src, n, val, (size_t)vlen);
        if (vlen >= 0)
            lsetxattr(dst, n, val, (size_t)vlen, 0);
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
static void make_backing_dir(lr_state *s, unsigned drive_idx,
                             const char *real_dir)
{
    struct stat st;
    if (lstat(real_dir, &st) == 0)
        return;

    /* Virtual path = '/' + the part after the drive directory */
    char vpath[PATH_MAX];
    snprintf(vpath, sizeof(vpath), "/%s",
             real_dir + strlen(s->drives[drive_idx].dir));

    for (unsigned i = 0; i < s->drive_count; i++) {
        if (i == drive_idx)
            continue;
        char other[PATH_MAX];
        real_path_on_drive(s, i, vpath, other, sizeof(other));
        if (lstat(other, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (mkdir(real_dir, st.st_mode & 07777) == 0)
                copy_dir_xattrs(other, real_dir);
            return;
        }
    }
    mkdir(real_dir, 0755);
}

/*--------------------------------------------------------------------
 * Helper: create parent directories for real_file_path on drive_idx,
 * each one modelled on the same directory on another drive
 * (see make_backing_dir).
 *
 * Caller must hold state_lock (at least rdlock).
 *------------------------------------------------------------------*/
static void mkdirs_p(lr_state *s, unsigned drive_idx,
                     const char *real_file_path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", real_file_path);

    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp)
        return;
    *slash = '\0'; /* tmp is now the parent directory real path */

    size_t drive_dir_len = strlen(s->drives[drive_idx].dir);

    /* Walk from left, creating each missing component */
    for (char *p = tmp + drive_dir_len; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        make_backing_dir(s, drive_idx, tmp);
        *p = '/';
    }

    /* Final (leaf) directory */
    make_backing_dir(s, drive_idx, tmp);
}

/*--------------------------------------------------------------------
 * getattr
 *------------------------------------------------------------------*/
static int lr_getattr(const char *path, struct stat *st,
                      struct fuse_file_info *fi)
{
    (void)fi;
    lr_state *s = g_state;

    memset(st, 0, sizeof(*st));

    pthread_rwlock_rdlock(&s->state_lock);

    /* Root directory */
    if (strcmp(path, "/") == 0) {
        /* Use the first drive's root stat if available */
        for (unsigned i = 0; i < s->drive_count; i++) {
            char real[PATH_MAX];
            real_path_on_drive(s, i, "/", real, sizeof(real));
            struct stat real_st;
            if (lstat(real, &real_st) == 0 && S_ISDIR(real_st.st_mode)) {
                pthread_rwlock_unlock(&s->state_lock);
                *st = real_st;
                st->st_nlink = 2;
                return 0;
            }
        }
        pthread_rwlock_unlock(&s->state_lock);
        st->st_mode  = S_IFDIR | 0755;
        st->st_nlink = 2;
        return 0;
    }

    /* Real file? */
    lr_file *f = state_find_file(s, path);
    if (f) {
        struct stat real_st;
        if (lstat(f->real_path, &real_st) == 0) {
            *st = real_st;
        } else {
            /* File in table but not on disk: use stored metadata */
            st->st_mode          = f->mode ? f->mode : (S_IFREG | 0644);
            st->st_nlink         = 1;
            st->st_size          = f->size;
            st->st_uid           = f->uid;
            st->st_gid           = f->gid;
            st->st_mtim.tv_sec   = f->mtime_sec;
            st->st_mtim.tv_nsec  = f->mtime_nsec;
        }
        pthread_rwlock_unlock(&s->state_lock);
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
        pthread_rwlock_unlock(&s->state_lock);
        return 0;
    }

    /* Directory? Check dir_table first (authoritative), then real dirs. */
    if (is_any_dir(s, path)) {
        lr_dir *d = state_find_dir(s, path);
        if (d) {
            st->st_mode        = S_IFDIR | (d->mode & 07777);
            st->st_nlink       = 2;
            st->st_uid         = d->uid;
            st->st_gid         = d->gid;
            st->st_mtim.tv_sec  = d->mtime_sec;
            st->st_mtim.tv_nsec = d->mtime_nsec;
            pthread_rwlock_unlock(&s->state_lock);
            return 0;
        }
        for (unsigned i = 0; i < s->drive_count; i++) {
            char real[PATH_MAX];
            real_path_on_drive(s, i, path, real, sizeof(real));
            struct stat real_st;
            if (lstat(real, &real_st) == 0 && S_ISDIR(real_st.st_mode)) {
                pthread_rwlock_unlock(&s->state_lock);
                *st = real_st;
                st->st_nlink = 2;
                return 0;
            }
        }
        /* Virtual dir with no backing real directory */
        pthread_rwlock_unlock(&s->state_lock);
        st->st_mode  = S_IFDIR | 0755;
        st->st_nlink = 2;
        return 0;
    }

    pthread_rwlock_unlock(&s->state_lock);
    return -ENOENT;
}

/*--------------------------------------------------------------------
 * readdir
 *------------------------------------------------------------------*/
static int lr_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                      off_t offset, struct fuse_file_info *fi,
                      enum fuse_readdir_flags flags)
{
    (void)offset; (void)fi;
    lr_state *s = g_state;
    int use_plus = (flags & FUSE_READDIR_PLUS) != 0;

    filler(buf, ".",  NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    size_t path_len = strlen(path);

    /* Track emitted names to avoid duplicates */
    char  **seen     = NULL;
    size_t  seen_cap = 0;
    size_t  seen_cnt = 0;

    /* Returns 1 if name was already seen, 0 otherwise (and adds it) */
#define SEEN_ADD(nm) ({                                              \
    int _found = 0;                                                  \
    for (size_t _i = 0; _i < seen_cnt; _i++) {                      \
        if (strcmp(seen[_i], (nm)) == 0) { _found = 1; break; }     \
    }                                                                \
    if (!_found) {                                                   \
        if (seen_cnt == seen_cap) {                                  \
            size_t _nc = seen_cap ? seen_cap * 2 : 32;              \
            char **_p = realloc(seen, _nc * sizeof(char *));         \
            if (_p) { seen = _p; seen_cap = _nc; }                  \
            else    { _found = 1; /* skip to avoid NULL deref */  } \
        }                                                            \
        if (!_found) seen[seen_cnt++] = strdup(nm);                  \
    }                                                                \
    _found;                                                          \
})

    pthread_rwlock_rdlock(&s->state_lock);
    lr_list_node *node = lr_list_head(&s->file_list);

    while (node) {
        lr_file *f = (lr_file *)node->data;
        const char *fp = f->vpath;

        if (strncmp(fp, path, path_len) != 0) {
            node = node->next;
            continue;
        }

        const char *rest = fp + path_len;
        if (path_len > 1 && rest[0] != '/') {
            node = node->next;
            continue;
        }
        if (path_len == 1 && rest[0] == '/')
            rest++;
        else if (path_len > 1 && rest[0] == '/')
            rest++;

        if (rest[0] == '\0') {
            node = node->next;
            continue;
        }

        char name[NAME_MAX + 1];
        const char *slash = strchr(rest, '/');
        if (slash) {
            size_t n = (size_t)(slash - rest);
            if (n >= sizeof(name)) n = sizeof(name) - 1;
            strncpy(name, rest, n);
            name[n] = '\0';
        } else {
            strncpy(name, rest, sizeof(name) - 1);
            name[sizeof(name)-1] = '\0';
        }

        if (!SEEN_ADD(name)) {
            struct stat st;
            struct stat *stp = NULL;
            enum fuse_fill_dir_flags fill_flags = 0;
            if (use_plus && !slash) {
                /* Direct file — fill stat from real path or stored metadata */
                memset(&st, 0, sizeof(st));
                if (lstat(f->real_path, &st) != 0) {
                    st.st_mode         = f->mode ? f->mode : (S_IFREG | 0644);
                    st.st_nlink        = 1;
                    st.st_size         = f->size;
                    st.st_uid          = f->uid;
                    st.st_gid          = f->gid;
                    st.st_mtim.tv_sec  = f->mtime_sec;
                    st.st_mtim.tv_nsec = f->mtime_nsec;
                }
                stp        = &st;
                fill_flags = FUSE_FILL_DIR_PLUS;
            }
            filler(buf, name, stp, 0, fill_flags);
        }
        node = node->next;
    }

    /* Add symlinks in this directory */
    node = lr_list_head(&s->symlink_list);
    while (node) {
        lr_symlink *sl_entry = (lr_symlink *)node->data;
        const char *fp = sl_entry->vpath;
        node = node->next;

        if (strncmp(fp, path, path_len) != 0)
            continue;
        const char *rest = fp + path_len;
        if (path_len > 1 && rest[0] != '/')
            continue;
        if (path_len == 1 && rest[0] == '/')
            rest++;
        else if (path_len > 1 && rest[0] == '/')
            rest++;

        if (rest[0] == '\0')
            continue;

        /* Only direct children: no further slash */
        if (strchr(rest, '/') != NULL)
            continue;

        if (!SEEN_ADD(rest)) {
            struct stat st;
            struct stat *stp = NULL;
            enum fuse_fill_dir_flags fill_flags = 0;
            if (use_plus) {
                memset(&st, 0, sizeof(st));
                st.st_mode         = S_IFLNK | 0777;
                st.st_nlink        = 1;
                st.st_size         = (off_t)strlen(sl_entry->target);
                st.st_uid          = sl_entry->uid;
                st.st_gid          = sl_entry->gid;
                st.st_mtim.tv_sec  = sl_entry->mtime_sec;
                st.st_mtim.tv_nsec = sl_entry->mtime_nsec;
                stp        = &st;
                fill_flags = FUSE_FILL_DIR_PLUS;
            }
            filler(buf, rest, stp, 0, fill_flags);
        }
    }

    /* Also scan real drive directories for subdirs not in file_table
     * (e.g. empty directories created via mkdir). */
    unsigned drive_count = s->drive_count;
    pthread_rwlock_unlock(&s->state_lock);

    for (unsigned i = 0; i < drive_count; i++) {
        char real[PATH_MAX];
        pthread_rwlock_rdlock(&s->state_lock);
        real_path_on_drive(s, i, path, real, sizeof(real));
        pthread_rwlock_unlock(&s->state_lock);

        DIR *dp = opendir(real);
        if (!dp)
            continue;
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            /* Only emit directories from this pass; files are owned by file_table */
            if (de->d_type == DT_DIR || de->d_type == DT_UNKNOWN) {
                char sub[PATH_MAX];
                snprintf(sub, sizeof(sub), "%s/%s", real, de->d_name);
                struct stat st;
                int have_stat = 0;
                if (de->d_type == DT_UNKNOWN || use_plus) {
                    have_stat = (lstat(sub, &st) == 0);
                    if (de->d_type == DT_UNKNOWN &&
                        (!have_stat || !S_ISDIR(st.st_mode)))
                        continue;
                }
                if (!SEEN_ADD(de->d_name)) {
                    /* For PLUS, prefer dir_table metadata if available */
                    if (use_plus && have_stat) {
                        char subvpath[PATH_MAX];
                        snprintf(subvpath, sizeof(subvpath), "%s/%s",
                                 strcmp(path, "/") == 0 ? "" : path,
                                 de->d_name);
                        pthread_rwlock_rdlock(&s->state_lock);
                        lr_dir *dd = state_find_dir(s, subvpath);
                        if (dd) {
                            st.st_mode        = S_IFDIR | (dd->mode & 07777);
                            st.st_uid         = dd->uid;
                            st.st_gid         = dd->gid;
                            st.st_mtim.tv_sec  = dd->mtime_sec;
                            st.st_mtim.tv_nsec = dd->mtime_nsec;
                            st.st_nlink       = 2;
                        }
                        pthread_rwlock_unlock(&s->state_lock);
                    }
                    filler(buf, de->d_name,
                           (use_plus && have_stat) ? &st : NULL, 0,
                           (use_plus && have_stat) ? FUSE_FILL_DIR_PLUS : 0);
                }
            }
        }
        closedir(dp);
    }

    for (size_t i = 0; i < seen_cnt; i++)
        free(seen[i]);
    free(seen);
#undef SEEN_ADD

    return 0;
}

/*--------------------------------------------------------------------
 * open / release
 *------------------------------------------------------------------*/
static int lr_open(const char *path, struct fuse_file_info *fi)
{
    lr_state *s = g_state;

    lr_fh_t *fh = malloc(sizeof(lr_fh_t));
    if (!fh)
        return -ENOMEM;

    /* Increment open_count before releasing the lock so the live-rebuild
     * thread never sees open_count == 0 while we are mid-open.
     * Use wrlock because open_count is a write. */
    pthread_rwlock_wrlock(&s->state_lock);
    lr_file *f = state_find_file(s, path);
    if (!f) {
        pthread_rwlock_unlock(&s->state_lock);
        free(fh);
        return -ENOENT;
    }
    char real[PATH_MAX];
    snprintf(real, sizeof(real), "%s", f->real_path);
    int has_parity = (s->parity != NULL && s->parity->levels > 0);
    f->open_count++;
    fh->file = f;

    int fd, saved;
    if (fi->flags & O_TRUNC) {
        /* The kernel passes O_TRUNC through, so this open empties the real
         * file; bring size and parity positions in line under the same lock. */
        fd = open(real, fi->flags & ~O_CREAT);
        saved = errno;
        if (fd >= 0)
            file_emptied(s, f, fd);
        pthread_rwlock_unlock(&s->state_lock);
    } else {
        pthread_rwlock_unlock(&s->state_lock);
        fd = open(real, fi->flags & ~O_CREAT);
        saved = errno;
    }
    if (fd >= 0) {
        fh->fd = fd;
        fi->fh = (uint64_t)(uintptr_t)fh;
        return 0;
    }

    /* Open failed.  For read-only opens, allow recovery via parity. */
    if ((fi->flags & O_ACCMODE) == O_RDONLY &&
        (saved == ENOENT || saved == EIO || saved == ENXIO) &&
        has_parity) {
        fh->fd = -1;
        fi->fh = (uint64_t)(uintptr_t)fh;
        return 0;
    }

    /* Open failed with no recovery path — undo the open_count increment. */
    free(fh);
    pthread_rwlock_wrlock(&s->state_lock);
    file_put(f);
    pthread_rwlock_unlock(&s->state_lock);
    return -saved;
}

static int lr_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    lr_fh_t  *fh = (lr_fh_t *)(uintptr_t)fi->fh;
    lr_state *s  = g_state;

    pthread_rwlock_wrlock(&s->state_lock);
    file_put(fh->file);
    pthread_rwlock_unlock(&s->state_lock);

    if (fh->fd >= 0)
        close(fh->fd);
    free(fh);
    return 0;
}

/*--------------------------------------------------------------------
 * read / write
 *------------------------------------------------------------------*/
static int lr_read(const char *path, char *buf, size_t size, off_t offset,
                   struct fuse_file_info *fi)
{
    (void)path;
    lr_fh_t *fh = (lr_fh_t *)(uintptr_t)fi->fh;

    if (fh->fd >= 0) {
        ssize_t n = pread(fh->fd, buf, size, offset);
        if (n >= 0)
            return (int)n;
        if (errno != EIO)
            return -errno;
    }

    /* EIO or dead-drive (fd == -1): attempt transparent recovery from parity */
    lr_state *s = g_state;
    pthread_rwlock_rdlock(&s->state_lock);

    /* An unlinked file has given up its parity positions: nothing to recover from. */
    lr_file *f = fh->file;
    if (f->unlinked || !s->parity || s->parity->levels == 0) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EIO;
    }

    uint32_t bs          = s->cfg.block_size;
    unsigned drive_idx   = f->drive_idx;
    uint32_t pos_start   = f->parity_pos_start;
    uint32_t block_count = f->block_count;
    int64_t  file_size   = f->size;

    if ((int64_t)offset >= file_size) {
        pthread_rwlock_unlock(&s->state_lock);
        return 0;
    }
    if ((int64_t)(offset + (off_t)size) > file_size)
        size = (size_t)(file_size - offset);

    uint32_t first_blk = (uint32_t)(offset / bs);
    uint32_t last_blk  = (uint32_t)((offset + (off_t)size - 1) / bs);

    void *tmp = malloc(bs);
    if (!tmp) {
        pthread_rwlock_unlock(&s->state_lock);
        return -ENOMEM;
    }

    ssize_t total = 0;
    for (uint32_t blk = first_blk; blk <= last_blk && blk < block_count; blk++) {
        uint32_t pos = pos_start + blk;
        if (parity_recover_block(s, drive_idx, pos, tmp) != 0) {
            /* Fail the whole request: the kernel takes a short read for
             * end of file and hands the caller zeros for the rest. */
            free(tmp);
            pthread_rwlock_unlock(&s->state_lock);
            return -EIO;
        }
        off_t    blk_base   = (off_t)blk * bs;
        off_t    copy_start = (offset > blk_base) ? (offset - blk_base) : 0;
        size_t   copy_len   = bs - (size_t)copy_start;
        if (copy_len > size - (size_t)total)
            copy_len = size - (size_t)total;
        memcpy(buf + total, (char *)tmp + copy_start, copy_len);
        total += (ssize_t)copy_len;
    }

    free(tmp);
    pthread_rwlock_unlock(&s->state_lock);
    return (int)total;
}

/*--------------------------------------------------------------------
 * create
 *------------------------------------------------------------------*/
static int lr_create(const char *path, mode_t mode,
                     struct fuse_file_info *fi)
{
    lr_state *s = g_state;

    lr_fh_t *fh = malloc(sizeof(lr_fh_t));
    if (!fh)
        return -ENOMEM;

    pthread_rwlock_wrlock(&s->state_lock);

    lr_file *existing_f = state_find_file(s, path);
    if (existing_f) {
        lr_file *f = existing_f;
        int fd = open(f->real_path, fi->flags, mode);
        if (fd < 0) {
            int saved = errno;
            pthread_rwlock_unlock(&s->state_lock);
            free(fh);
            return -saved;
        }
        if (fi->flags & O_TRUNC)
            file_emptied(s, f, fd);
        f->open_count++;
        pthread_rwlock_unlock(&s->state_lock);

        fh->fd   = fd;
        fh->file = f;
        fi->fh = (uint64_t)(uintptr_t)fh;
        return 0;
    }

    unsigned drive_idx = state_pick_drive(s);
    if (drive_idx == UINT32_MAX) {
        pthread_rwlock_unlock(&s->state_lock);
        free(fh);
        return -ENOSPC;
    }
    lr_drive *drive    = &s->drives[drive_idx];

    char real[PATH_MAX];
    const char *rel = path[0] == '/' ? path + 1 : path;
    snprintf(real, sizeof(real), "%s%s", drive->dir, rel);

    /* Create parent directories, inheriting modes from other drives */
    mkdirs_p(s, drive_idx, real);

    int fd = open(real, fi->flags | O_CREAT, mode);
    if (fd < 0) {
        int saved = errno;
        pthread_rwlock_unlock(&s->state_lock);
        free(fh);
        return -saved;
    }

    uint32_t pos_start = alloc_positions(&s->drives[drive_idx].pos_alloc, 0);

    lr_file *f = calloc(1, sizeof(lr_file));
    if (!f) {
        close(fd);
        pthread_rwlock_unlock(&s->state_lock);
        free(fh);
        return -ENOMEM;
    }

    snprintf(f->vpath,     sizeof(f->vpath),    "%s", path);
    snprintf(f->real_path, sizeof(f->real_path), "%s", real);
    f->drive_idx        = drive_idx;
    f->size             = 0;
    f->block_count      = 0;
    f->parity_pos_start = pos_start;
    f->mtime_sec        = time(NULL);

    /* Capture actual mode/uid/gid assigned by the kernel after creation */
    struct stat created_st;
    if (fstat(fd, &created_st) == 0) {
        f->mode = created_st.st_mode;
        f->uid  = created_st.st_uid;
        f->gid  = created_st.st_gid;
    } else {
        f->mode = S_IFREG | (mode & 0777);
        f->uid  = (uid_t)getuid();
        f->gid  = (gid_t)getgid();
        fprintf(stderr, "lr_create: fstat FAILED errno=%d fallback mode=%o uid=%u gid=%u\n",
                errno, (unsigned)f->mode, (unsigned)f->uid, (unsigned)f->gid);
    }

    state_insert_file(s, f);
    f->open_count = 1;
    state_rebuild_pos_index(s, drive_idx);

    pthread_rwlock_unlock(&s->state_lock);

    fh->fd   = fd;
    fh->file = f;
    fi->fh = (uint64_t)(uintptr_t)fh;
    return 0;
}

/*--------------------------------------------------------------------
 * symlink / readlink
 *------------------------------------------------------------------*/
static int lr_do_symlink(const char *target, const char *link_path)
{
    lr_state *s = g_state;

    if (strlen(target) >= PATH_MAX)
        return -ENAMETOOLONG;

    pthread_rwlock_wrlock(&s->state_lock);

    if (state_find_file(s, link_path) || state_find_dir(s, link_path) ||
        state_find_symlink(s, link_path)) {
        pthread_rwlock_unlock(&s->state_lock);
        return -EEXIST;
    }

    lr_symlink *sl = calloc(1, sizeof(lr_symlink));
    if (!sl) {
        pthread_rwlock_unlock(&s->state_lock);
        return -ENOMEM;
    }
    snprintf(sl->vpath,  PATH_MAX, "%s", link_path);
    snprintf(sl->target, PATH_MAX, "%s", target);
    sl->mtime_sec = time(NULL);
    sl->uid       = (uid_t)fuse_get_context()->uid;
    sl->gid       = (gid_t)fuse_get_context()->gid;

    state_insert_symlink(s, sl);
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
            pthread_rwlock_unlock(&s->state_lock);
            free(sl);
            return 0;
        }
        pthread_rwlock_unlock(&s->state_lock);
        return -ENOENT;
    }

    char real[PATH_MAX];
    snprintf(real, sizeof(real), "%s", f->real_path);
    file_drop(s, f);

    pthread_rwlock_unlock(&s->state_lock);

    /* unlink after releasing the lock: avoids holding wrlock during a
     * potentially slow disk operation. */
    unlink(real);
    return 0;
}

/*--------------------------------------------------------------------
 * rename
 *------------------------------------------------------------------*/

/* Fallback definitions in case the libc/kernel headers don't expose them */
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1u << 0)
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE  (1u << 1)
#endif

static int lr_rename(const char *from, const char *to, unsigned int flags)
{
    /* Atomic exchange of two paths is not supported */
    if (flags & RENAME_EXCHANGE)
        return -EINVAL;

    lr_state *s = g_state;

    pthread_rwlock_wrlock(&s->state_lock);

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
            /* Remove whatever the rename overwrites: a symlink or a file */
            lr_symlink *old_dest = state_remove_symlink(s, to);
            char old_file_real[PATH_MAX] = "";
            lr_file *old_file = state_find_file(s, to);
            if (old_file) {
                snprintf(old_file_real, sizeof(old_file_real), "%s",
                         old_file->real_path);
                file_drop(s, old_file);
            }
            /* Re-key the symlink under the new path */
            lr_hash_remove(&s->symlink_table, &sl->vpath_node);
            snprintf(sl->vpath, PATH_MAX, "%s", to);
            uint32_t h = lr_hash_string(sl->vpath);
            lr_hash_insert(&s->symlink_table, &sl->vpath_node, sl, h);
            pthread_rwlock_unlock(&s->state_lock);
            free(old_dest);
            if (old_file_real[0])
                unlink(old_file_real);
            return 0;
        }

        /* RENAME_NOREPLACE: fail if destination already exists */
        if ((flags & RENAME_NOREPLACE) && is_any_dir(s, to)) {
            pthread_rwlock_unlock(&s->state_lock);
            return -EEXIST;
        }

        size_t from_len = strlen(from);

        /* Rename the real backing directory on each drive that has it */
        int rc = 0;
        for (unsigned i = 0; i < s->drive_count && rc == 0; i++) {
            char real_from[PATH_MAX], real_to[PATH_MAX];
            real_path_on_drive(s, i, from, real_from, sizeof(real_from));
            real_path_on_drive(s, i, to,   real_to,   sizeof(real_to));
            struct stat st;
            if (lstat(real_from, &st) == 0 && S_ISDIR(st.st_mode)) {
                if (rename(real_from, real_to) != 0)
                    rc = -errno;
            }
        }
        if (rc != 0) {
            pthread_rwlock_unlock(&s->state_lock);
            return rc;
        }

        /* Update all lr_file vpaths whose prefix matches from */
        lr_list_node *node = lr_list_head(&s->file_list);
        while (node) {
            lr_file *file = (lr_file *)node->data;
            node = node->next;
            if (strncmp(file->vpath, from, from_len) == 0 &&
                (file->vpath[from_len] == '/' || file->vpath[from_len] == '\0')) {
                lr_hash_remove(&s->file_table, &file->vpath_node);
                char new_vpath[PATH_MAX];
                snprintf(new_vpath, sizeof(new_vpath), "%s%s",
                         to, file->vpath + from_len);
                snprintf(file->vpath, sizeof(file->vpath), "%s", new_vpath);
                const char *rel = file->vpath[0] == '/' ? file->vpath + 1 : file->vpath;
                snprintf(file->real_path, sizeof(file->real_path), "%s%s",
                         s->drives[file->drive_idx].dir, rel);
                uint32_t h = lr_hash_string(file->vpath);
                lr_hash_insert(&s->file_table, &file->vpath_node, file, h);
            }
        }

        /* Update all lr_dir entries whose vpath matches from or has it as prefix */
        node = lr_list_head(&s->dir_list);
        while (node) {
            lr_dir *dir = (lr_dir *)node->data;
            node = node->next;
            if (strcmp(dir->vpath, from) == 0 ||
                (strncmp(dir->vpath, from, from_len) == 0 &&
                 dir->vpath[from_len] == '/')) {
                lr_hash_remove(&s->dir_table, &dir->vpath_node);
                char new_vpath[PATH_MAX];
                snprintf(new_vpath, sizeof(new_vpath), "%s%s",
                         to, dir->vpath + from_len);
                snprintf(dir->vpath, sizeof(dir->vpath), "%s", new_vpath);
                uint32_t h = lr_hash_string(dir->vpath);
                lr_hash_insert(&s->dir_table, &dir->vpath_node, dir, h);
            }
        }

        /* Update all lr_symlink entries whose vpath has from as prefix */
        node = lr_list_head(&s->symlink_list);
        while (node) {
            lr_symlink *sl = (lr_symlink *)node->data;
            node = node->next;
            if (strncmp(sl->vpath, from, from_len) == 0 &&
                (sl->vpath[from_len] == '/' || sl->vpath[from_len] == '\0')) {
                lr_hash_remove(&s->symlink_table, &sl->vpath_node);
                char new_vpath[PATH_MAX];
                snprintf(new_vpath, sizeof(new_vpath), "%s%s",
                         to, sl->vpath + from_len);
                snprintf(sl->vpath, sizeof(sl->vpath), "%s", new_vpath);
                uint32_t h = lr_hash_string(sl->vpath);
                lr_hash_insert(&s->symlink_table, &sl->vpath_node, sl, h);
            }
        }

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

    char old_real[PATH_MAX];
    snprintf(old_real, sizeof(old_real), "%s", f->real_path);

    char new_real[PATH_MAX];
    const char *rel = to[0] == '/' ? to + 1 : to;
    snprintf(new_real, sizeof(new_real), "%s%s",
             s->drives[f->drive_idx].dir, rel);

    lr_hash_remove(&s->file_table, &f->vpath_node);
    lr_list_remove(&s->file_list, &f->list_node);

    snprintf(f->vpath,     sizeof(f->vpath),    "%s", to);
    snprintf(f->real_path, sizeof(f->real_path), "%s", new_real);

    /* Create parent directories for new path, inheriting modes */
    mkdirs_p(s, f->drive_idx, new_real);

    if (rename(old_real, new_real) != 0) {
        int saved = errno;
        /* Rollback: restore f to its original path */
        snprintf(f->vpath,     sizeof(f->vpath),    "%s", from);
        snprintf(f->real_path, sizeof(f->real_path), "%s", old_real);
        state_insert_file(s, f);
        pthread_rwlock_unlock(&s->state_lock);
        return -saved;
    }

    /* rename() succeeded: discard whatever was at the destination.  A file
     * on the same drive was replaced by rename(2) itself; one on another
     * drive still has its real file, which must go too or it would linger
     * as an orphan and resurface under a later create of the same name. */
    if (existing) {
        if (existing->drive_idx != f->drive_idx)
            unlink(existing->real_path);
        file_drop(s, existing);
    }
    free(state_remove_symlink(s, to));

    /* f was out of file_list while the destination was dropped, so any
     * position index rebuilt in between is missing it. */
    state_insert_file(s, f);
    state_rebuild_pos_index(s, f->drive_idx);

    pthread_rwlock_unlock(&s->state_lock);
    return 0;
}

/*--------------------------------------------------------------------
 * mkdir / rmdir
 *------------------------------------------------------------------*/
static int lr_mkdir(const char *path, mode_t mode)
{
    lr_state *s = g_state;

    /* Pre-allocate the dir record before taking the lock to avoid
     * holding wrlock during malloc (which may block). */
    lr_dir *d = calloc(1, sizeof(lr_dir));

    pthread_rwlock_wrlock(&s->state_lock);
    unsigned drive_idx = state_pick_drive(s);
    if (drive_idx >= s->drive_count) {
        pthread_rwlock_unlock(&s->state_lock);
        free(d);
        return -ENOSPC;
    }
    char real[PATH_MAX];
    real_path_on_drive(s, drive_idx, path, real, sizeof(real));

    /* Ensure parent directories exist on this drive before mkdir. */
    mkdirs_p(s, drive_idx, real);

    /* Keep wrlock held through mkdir: prevents a concurrent lr_mkdir for the
     * same path from inserting a duplicate dir_table entry. */
    if (mkdir(real, mode) != 0) {
        int saved = errno;
        pthread_rwlock_unlock(&s->state_lock);
        free(d);
        return -saved;
    }

    /* Record directory metadata in dir_table */
    if (d) {
        snprintf(d->vpath, PATH_MAX, "%s", path);
        struct stat st;
        if (lstat(real, &st) == 0) {
            d->mode       = st.st_mode;
            d->uid        = st.st_uid;
            d->gid        = st.st_gid;
            d->mtime_sec  = st.st_mtim.tv_sec;
            d->mtime_nsec = st.st_mtim.tv_nsec;
        } else {
            d->mode = S_IFDIR | (mode & 07777);
        }
        state_insert_dir(s, d);
    }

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

    /* If any drive rejects the rmdir, leave dir_table alone — the virtual
     * directory still exists. */
    int rc = 0;
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        real_path_on_drive(s, i, path, real, sizeof(real));
        if (rmdir(real) != 0 && errno != ENOENT)
            rc = -errno;
    }
    if (rc != 0) {
        pthread_rwlock_unlock(&s->state_lock);
        return rc;
    }

    lr_dir *d = state_remove_dir(s, path);
    pthread_rwlock_unlock(&s->state_lock);
    free(d);
    return 0;
}

/*--------------------------------------------------------------------
 * truncate
 *------------------------------------------------------------------*/
static int lr_truncate(const char *path, off_t size,
                       struct fuse_file_info *fi)
{
    (void)fi;
    lr_state *s = g_state;

    pthread_rwlock_wrlock(&s->state_lock);

    lr_file *f = state_find_file(s, path);
    if (!f) {
        pthread_rwlock_unlock(&s->state_lock);
        return -ENOENT;
    }

    int rc = truncate(f->real_path, size);
    if (rc != 0) {
        int saved = errno;
        pthread_rwlock_unlock(&s->state_lock);
        return -saved;
    }

    drop_suid_sgid(f, -1);

    uint32_t old_blocks = f->block_count;
    uint32_t new_blocks = blocks_for_size((uint64_t)size, s->cfg.block_size);

    f->size        = (int64_t)size;
    f->block_count = new_blocks;

    lr_pos_allocator *pa = &s->drives[f->drive_idx].pos_alloc;
    if (new_blocks > old_blocks) {
        uint32_t dirty_start, dirty_count;
        if (old_blocks == 0) {
            uint32_t new_pos = alloc_positions(pa, new_blocks);
            if (new_pos == UINT32_MAX) {
                f->block_count = 0;   /* nothing allocated: no parity coverage */
                pthread_rwlock_unlock(&s->state_lock);
                return -ENOSPC;
            }
            f->parity_pos_start = new_pos;
            dirty_start = f->parity_pos_start;
            dirty_count = new_blocks;
        } else if (f->parity_pos_start + old_blocks == pa->next_free) {
            dirty_start = f->parity_pos_start + old_blocks;
            dirty_count = new_blocks - old_blocks;
            pa->next_free += dirty_count;
        } else {
            /* Relocating: parity at the old positions still encodes this
             * file's data, so it must be recomputed without it. */
            if (s->journal)
                journal_mark_dirty_range(s->journal,
                                         f->parity_pos_start, old_blocks);
            free_positions(pa, f->parity_pos_start, old_blocks);
            uint32_t new_pos = alloc_positions(pa, new_blocks);
            if (new_pos == UINT32_MAX) {
                f->block_count = 0;
                state_rebuild_pos_index(s, f->drive_idx);
                pthread_rwlock_unlock(&s->state_lock);
                return -ENOSPC;
            }
            f->parity_pos_start = new_pos;
            dirty_start = f->parity_pos_start;
            dirty_count = new_blocks;
        }
        if (s->journal)
            journal_mark_dirty_range(s->journal, dirty_start, dirty_count);
    } else if (new_blocks < old_blocks) {
        if (s->journal)
            journal_mark_dirty_range(s->journal,
                                     f->parity_pos_start + new_blocks,
                                     old_blocks - new_blocks);
        free_positions(pa,
                       f->parity_pos_start + new_blocks,
                       old_blocks - new_blocks);
    }

    state_rebuild_pos_index(s, f->drive_idx);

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

    pthread_rwlock_rdlock(&s->state_lock);
    unsigned count = s->drive_count;
    pthread_rwlock_unlock(&s->state_lock);

    /* Accumulate in bytes so drives with different f_frsize are comparable */
    uint64_t total_bytes = 0, free_bytes = 0, avail_bytes = 0;
    unsigned long bsize = 4096;

    for (unsigned i = 0; i < count; i++) {
        pthread_rwlock_rdlock(&s->state_lock);
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s", s->drives[i].dir);
        pthread_rwlock_unlock(&s->state_lock);

        struct statvfs dsv;
        if (statvfs(dir, &dsv) == 0) {
            total_bytes += (uint64_t)dsv.f_blocks * dsv.f_frsize;
            free_bytes  += (uint64_t)dsv.f_bfree  * dsv.f_frsize;
            avail_bytes += (uint64_t)dsv.f_bavail  * dsv.f_frsize;
            if (dsv.f_frsize > bsize)
                bsize = dsv.f_frsize;
        }
    }

    sv->f_bsize   = bsize;
    sv->f_frsize  = bsize;
    sv->f_blocks  = bsize ? total_bytes / bsize : 0;
    sv->f_bfree   = bsize ? free_bytes  / bsize : 0;
    sv->f_bavail  = bsize ? avail_bytes / bsize : 0;
    sv->f_namemax = 255;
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
        char real[PATH_MAX];
        snprintf(real, sizeof(real), "%s", f->real_path);
        int rc = utimensat(AT_FDCWD, real, ts, 0);
        if (rc == 0) {
            struct stat st;
            if (lstat(real, &st) == 0) {
                f->mtime_sec  = st.st_mtim.tv_sec;
                f->mtime_nsec = st.st_mtim.tv_nsec;
            }
        }
        pthread_rwlock_unlock(&s->state_lock);
        return rc ? -errno : 0;
    }

    /* Symlink: update mtime in-memory */
    {
        lr_symlink *sl = state_find_symlink(s, path);
        if (sl) {
            set_mtime(&sl->mtime_sec, &sl->mtime_nsec, &ts[1]);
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
            real_path_on_drive(s, i, path, real, sizeof(real));
            struct stat st;
            if (lstat(real, &st) == 0 && S_ISDIR(st.st_mode)) {
                if (utimensat(AT_FDCWD, real, ts, 0) == 0) {
                    ret = 0;
                    if (d && lstat(real, &st) == 0) {
                        d->mtime_sec  = st.st_mtim.tv_sec;
                        d->mtime_nsec = st.st_mtim.tv_nsec;
                    }
                } else if (ret == -ENOENT) {
                    ret = -errno;
                }
            }
        }
        /* Virtual-only dir: store the times even with no real backing */
        if (ret == -ENOENT && is_virtual_dir(s, path)) {
            if (d)
                set_mtime(&d->mtime_sec, &d->mtime_nsec, &ts[1]);
            ret = 0;
        }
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
        char real[PATH_MAX];
        snprintf(real, sizeof(real), "%s", f->real_path);
        int rc = chmod(real, mode);
        if (rc == 0)
            f->mode = (f->mode & ~(mode_t)07777) | (mode & 07777);
        pthread_rwlock_unlock(&s->state_lock);
        return rc ? -errno : 0;
    }

    /* Symlink: chmod has no meaning; accept silently */
    if (state_find_symlink(s, path)) {
        pthread_rwlock_unlock(&s->state_lock);
        return 0;
    }

    /* Directory: apply to every drive that has it, update dir_table */
    if (is_any_dir(s, path)) {
        lr_dir *d = dir_get_or_create(s, path);
        unsigned count = s->drive_count;
        int ret = -ENOENT;
        for (unsigned i = 0; i < count; i++) {
            char real[PATH_MAX];
            real_path_on_drive(s, i, path, real, sizeof(real));
            struct stat st;
            if (lstat(real, &st) == 0 && S_ISDIR(st.st_mode)) {
                if (chmod(real, mode) == 0)
                    ret = 0;
                else if (ret == -ENOENT)
                    ret = -errno;
            }
        }
        if (d)
            d->mode = (d->mode & ~(mode_t)07777) | (mode & 07777);
        if (ret == -ENOENT && is_virtual_dir(s, path))
            ret = 0;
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
        char real[PATH_MAX];
        snprintf(real, sizeof(real), "%s", f->real_path);
        int rc = lchown(real, uid, gid);
        if (rc == 0) {
            if (uid != (uid_t)-1) f->uid = uid;
            if (gid != (gid_t)-1) f->gid = gid;
            /* A change of owner clears setuid/setgid on the real file */
            struct stat st;
            if (lstat(real, &st) == 0)
                f->mode = st.st_mode;
        }
        pthread_rwlock_unlock(&s->state_lock);
        return rc ? -errno : 0;
    }

    /* Symlink: update uid/gid in-memory */
    {
        lr_symlink *sl = state_find_symlink(s, path);
        if (sl) {
            if (uid != (uid_t)-1) sl->uid = uid;
            if (gid != (gid_t)-1) sl->gid = gid;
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
            real_path_on_drive(s, i, path, real, sizeof(real));
            struct stat st;
            if (lstat(real, &st) == 0 && S_ISDIR(st.st_mode)) {
                if (lchown(real, uid, gid) == 0)
                    ret = 0;
                else if (ret == -ENOENT)
                    ret = -errno;
            }
        }
        if (d) {
            if (uid != (uid_t)-1) d->uid = uid;
            if (gid != (gid_t)-1) d->gid = gid;
        }
        if (ret == -ENOENT && is_virtual_dir(s, path))
            ret = 0;
        pthread_rwlock_unlock(&s->state_lock);
        return ret;
    }

    pthread_rwlock_unlock(&s->state_lock);
    return -ENOENT;
}

/*--------------------------------------------------------------------
 * flush / fsync
 *------------------------------------------------------------------*/
static int lr_flush(const char *path, struct fuse_file_info *fi)
{
    (void)path; (void)fi;
    return 0;
}

static int lr_fsync(const char *path, int datasync,
                    struct fuse_file_info *fi)
{
    (void)path;
    lr_fh_t  *fh = (lr_fh_t *)(uintptr_t)fi->fh;
    lr_state *s  = g_state;
    (void)datasync;

    if (fh->fd < 0)
        return -EIO;

    /* Sync the real file data first */
    if (fdatasync(fh->fd) != 0)
        return -errno;

    /* Then bring parity up to date, so the caller's durability guarantee
     * covers it too.  Writes have already marked what they changed; nothing
     * is marked here, since recomputing parity that is current gains nothing
     * and, while another drive is missing, cannot be done at all. */
    if (s->journal)
        journal_flush(s->journal);

    return 0;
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

    ssize_t n = pwrite(fh->fd, buf, size, offset);
    if (n < 0)
        return -errno;

    int64_t new_end = (int64_t)(offset + n);

    pthread_rwlock_wrlock(&s->state_lock);
    lr_file *f = fh->file;
    drop_suid_sgid(f, fh->fd);
    if (!f->unlinked) {   /* an unlinked file has no metadata or parity to maintain */
        uint32_t bs         = s->cfg.block_size;
        uint32_t old_blocks = f->block_count;
        uint32_t new_blocks = blocks_for_size(
                (uint64_t)(new_end > f->size ? new_end : f->size), bs);
        uint32_t dirty_start = 0, dirty_count = 0;

        lr_pos_allocator *pa = &s->drives[f->drive_idx].pos_alloc;
        if (new_blocks > old_blocks) {
            if (old_blocks == 0) {
                uint32_t new_pos = alloc_positions(pa, new_blocks);
                if (new_pos == UINT32_MAX) {
                    /* Write succeeded but parity namespace exhausted;
                     * leave block_count = 0 (no parity coverage). */
                    fprintf(stderr, "liveraid: parity namespace exhausted for %s\n",
                            f->vpath);
                } else {
                    f->parity_pos_start = new_pos;
                    dirty_start = f->parity_pos_start;
                    dirty_count = new_blocks;
                    f->block_count = new_blocks;
                    state_rebuild_pos_index(s, f->drive_idx);
                }
            } else if (f->parity_pos_start + old_blocks == pa->next_free) {
                dirty_start = f->parity_pos_start + old_blocks;
                dirty_count = new_blocks - old_blocks;
                pa->next_free += dirty_count;
                f->block_count = new_blocks;
                state_rebuild_pos_index(s, f->drive_idx);
            } else {
                /* Relocating: parity at the old positions still encodes this
                 * file's data, so it must be recomputed without it. */
                if (s->journal)
                    journal_mark_dirty_range(s->journal,
                                             f->parity_pos_start, old_blocks);
                free_positions(pa, f->parity_pos_start, old_blocks);
                uint32_t new_pos = alloc_positions(pa, new_blocks);
                if (new_pos == UINT32_MAX) {
                    f->block_count = 0;
                    state_rebuild_pos_index(s, f->drive_idx);
                    fprintf(stderr, "liveraid: parity namespace exhausted for %s\n",
                            f->vpath);
                } else {
                    f->parity_pos_start = new_pos;
                    dirty_start = f->parity_pos_start;
                    dirty_count = new_blocks;
                    f->block_count = new_blocks;
                    state_rebuild_pos_index(s, f->drive_idx);
                }
            }
        }

        if (new_end > f->size)
            f->size = new_end;

        if (f->block_count > 0 && s->journal) {
            if (dirty_count > 0)
                journal_mark_dirty_range(s->journal, dirty_start, dirty_count);

            uint32_t first_blk = (uint32_t)(offset / bs);
            uint32_t last_blk  = (uint32_t)((offset + n - 1) / bs);
            if (last_blk < f->block_count)
                journal_mark_dirty_range(s->journal,
                                         f->parity_pos_start + first_blk,
                                         last_blk - first_blk + 1);
        }
    }
    pthread_rwlock_unlock(&s->state_lock);

    return (int)n;
}

/*--------------------------------------------------------------------
 * destroy
 *------------------------------------------------------------------*/
static void lr_destroy(void *private_data)
{
    (void)private_data;
    lr_state *s = g_state;
    if (!s)
        return;

    /* Stop control server before tearing down state */
    if (s->ctrl) {
        ctrl_stop(s->ctrl);
        free(s->ctrl);
        s->ctrl = NULL;
    }

    if (s->journal) {
        journal_flush(s->journal);
        journal_done(s->journal);
        free(s->journal);
        s->journal = NULL;
    }

    metadata_save(s);
    s->metadata_saved = 1;

    if (s->parity) {
        parity_close(s->parity);
        free(s->parity);
        s->parity = NULL;
    }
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
static int backing_unavailable(int err)
{
    return err == ENOENT || err == EIO || err == ENXIO;
}

/* Real path of vpath's backing directory on a drive; 0 if it has none. */
static int backing_dir(lr_state *s, unsigned drive_idx, const char *vpath,
                       char *real, size_t real_sz)
{
    struct stat st;
    real_path_on_drive(s, drive_idx, vpath, real, real_sz);
    return lstat(real, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Result of trying to change an attribute of a symlink: the kernel refuses
 * user.* on symlinks, and there is nowhere to store the other namespaces. */
static int symlink_xattr_refusal(const char *name)
{
    return strncmp(name, "user.", 5) == 0 ? -EPERM : -EOPNOTSUPP;
}

static int dir_getxattr(lr_state *s, const char *path, const char *name,
                        char *value, size_t size)
{
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        if (!backing_dir(s, i, path, real, sizeof(real)))
            continue;
        ssize_t res = lgetxattr(real, name, value, size);
        if (res >= 0)
            return (int)res;
        if (errno != ENODATA)
            return -errno;
    }
    return -ENODATA;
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
        ssize_t len = llistxattr(real, NULL, 0);
        if (len == 0)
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
        len = llistxattr(real, names, (size_t)len);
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
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        if (!backing_dir(s, i, path, real, sizeof(real)))
            continue;
        if (lsetxattr(real, name, value, size, 0) != 0)
            return -errno;
        ret = 0;
    }
    return ret;
}

/* Caller holds state_lock (wrlock). */
static int dir_removexattr(lr_state *s, const char *path, const char *name)
{
    int ret = -ENOENT;      /* no backing directory on any drive */
    for (unsigned i = 0; i < s->drive_count; i++) {
        char real[PATH_MAX];
        if (!backing_dir(s, i, path, real, sizeof(real)))
            continue;
        if (lremovexattr(real, name) == 0)
            ret = 0;
        else if (errno != ENODATA)
            return -errno;
        else if (ret == -ENOENT)
            ret = -ENODATA;
    }
    return ret;
}

static int lr_getxattr(const char *path, const char *name,
                       char *value, size_t size)
{
    lr_state *s = g_state;
    int ret;

    pthread_rwlock_rdlock(&s->state_lock);
    lr_file *f = state_find_file(s, path);
    if (f) {
        ssize_t res = lgetxattr(f->real_path, name, value, size);
        if (res >= 0)
            ret = (int)res;
        else
            ret = backing_unavailable(errno) ? -ENODATA : -errno;
    } else if (state_find_symlink(s, path)) {
        ret = -ENODATA;
    } else if (is_any_dir(s, path)) {
        ret = dir_getxattr(s, path, name, value, size);
    } else {
        ret = -ENOENT;
    }
    pthread_rwlock_unlock(&s->state_lock);
    return ret;
}

static int lr_listxattr(const char *path, char *list, size_t size)
{
    lr_state *s = g_state;
    int ret;

    pthread_rwlock_rdlock(&s->state_lock);
    lr_file *f = state_find_file(s, path);
    if (f) {
        ssize_t res = llistxattr(f->real_path, list, size);
        if (res >= 0)
            ret = (int)res;
        else
            ret = backing_unavailable(errno) ? 0 : -errno;
    } else if (state_find_symlink(s, path)) {
        ret = 0;
    } else if (is_any_dir(s, path)) {
        ret = dir_listxattr(s, path, list, size);
    } else {
        ret = -ENOENT;
    }
    pthread_rwlock_unlock(&s->state_lock);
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
        ret = lsetxattr(f->real_path, name, value, size, flags) ? -errno : 0;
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
        ret = lremovexattr(f->real_path, name) ? -errno : 0;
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
static void *lr_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)cfg;
    lr_state *s = g_state;

    /* Threads start here rather than in main(): by now libfuse has forked
     * into the background (unless -f was given), and a thread created before
     * that fork would exist only in the parent that has since exited. */
    if (s->journal && journal_start(s->journal) != 0) {
        fprintf(stderr, "liveraid: warning: could not start the journal "
                        "worker, running without parity updates\n");
        journal_done(s->journal);
        free(s->journal);
        s->journal = NULL;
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
    .getxattr    = lr_getxattr,
    .listxattr   = lr_listxattr,
    .setxattr    = lr_setxattr,
    .removexattr = lr_removexattr,
    .destroy     = lr_destroy,
};
