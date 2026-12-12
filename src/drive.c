#define _GNU_SOURCE   /* mkostemp */
#include "drive.h"
#include "dcall.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <libgen.h>
#include <dirent.h>
#include <pthread.h>

int drive_new_array_id(char out[33])
{
    unsigned char raw[16];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    size_t got = 0;
    while (got < sizeof(raw)) {
        ssize_t n = read(fd, raw + got, sizeof(raw) - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            return -1;
        }
        got += (size_t)n;
    }
    close(fd);
    for (unsigned i = 0; i < sizeof(raw); i++)
        snprintf(out + 2 * i, 3, "%02x", raw[i]);
    return 0;
}

static void marker_path(const lr_state *s, unsigned d, char *buf, size_t sz)
{
    /* drive dir ends in '/' (state_init) */
    snprintf(buf, sz, "%s%s", s->drives[d].dir, LR_DRIVE_MARKER);
}

int drive_marker_status(lr_state *s, unsigned d, char *other)
{
    char path[PATH_MAX + 32];
    marker_path(s, d, path, sizeof(path));

    /* Through the drive's pool: the journal worker rechecks a missing
     * drive, and a drive that comes back hung must not stop the drain. */
    struct stat st;
    if (dc_lstat(s, d, path, &st) != 0)
        return errno == ENOENT || errno == ENOTDIR ? LR_MARK_NONE
                                                   : LR_MARK_UNREADABLE;
    if (!S_ISREG(st.st_mode))
        return LR_MARK_UNREADABLE;          /* not followed, not read */
    char   buf[512];
    size_t got = st.st_size < (off_t)sizeof(buf) - 1 ? (size_t)st.st_size
                                                     : sizeof(buf) - 1;
    if (dc_read_block(s, d, path, 0, got, buf, sizeof(buf)) != 0)
        return errno == ENOENT ? LR_MARK_NONE : LR_MARK_UNREADABLE;
    buf[got] = '\0';

    char arr[64] = "", name[64] = "";
    if (strncmp(buf, "liveraid drive\n", 15) != 0)
        return LR_MARK_GARBAGE;
    const char *a = strstr(buf, "\narray: ");
    const char *n = strstr(buf, "\nname: ");
    if (!a || !n || sscanf(a + 8, "%63s", arr) != 1 ||
        sscanf(n + 7, "%63s", name) != 1)
        return LR_MARK_GARBAGE;

    if (strcmp(arr, s->array_id) != 0)
        return LR_MARK_OTHER_ARRAY;
    if (strcmp(name, s->drives[d].name) != 0) {
        if (other)
            snprintf(other, 64, "%s", name);
        return LR_MARK_OTHER_DRIVE;
    }
    return LR_MARK_OK;
}

int drive_write_marker(const lr_state *s, unsigned d)
{
    char path[PATH_MAX + 32], tmp[PATH_MAX + 40], body[256];
    marker_path(s, d, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int len = snprintf(body, sizeof(body),
                       "liveraid drive\narray: %s\nname: %s\n",
                       s->array_id, s->drives[d].name);

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    int ok = write(fd, body, (size_t)len) == len && fsync(fd) == 0;
    int err = errno;
    if (close(fd) != 0 && ok) {
        ok  = 0;
        err = errno;
    }
    if (ok && rename(tmp, path) != 0) {
        ok  = 0;
        err = errno;
    }
    if (!ok) {
        unlink(tmp);
        errno = err;
        return -1;
    }
    int dfd = open(s->drives[d].dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    return 0;
}

int drive_is_mountpoint(const lr_state *s, unsigned d)
{
    char parent[PATH_MAX + 4];
    struct stat st, pst;
    if (stat(s->drives[d].dir, &st) != 0 || !S_ISDIR(st.st_mode))
        return -1;
    snprintf(parent, sizeof(parent), "%s..", s->drives[d].dir);
    if (stat(parent, &pst) != 0)
        return -1;
    /* A mount root is on another device than its parent, or is its own
     * parent ("/"). */
    return st.st_dev != pst.st_dev || st.st_ino == pst.st_ino;
}

static void set_absent(lr_state *s, unsigned d, int v)
{
    __atomic_store_n(&s->drives[d].absent, v, __ATOMIC_RELAXED);
}

int drive_check_all(lr_state *s, uint64_t initialised[4], int init_new)
{
    unsigned nfiles[LR_DRIVE_MAX] = { 0 };
    lr_list_node *node;
    for (node = lr_list_head(&s->file_list); node; node = node->next) {
        lr_file *f = (lr_file *)node->data;
        if (f->drive_idx < s->drive_count)
            nfiles[f->drive_idx]++;
    }
    if (initialised)
        memset(initialised, 0, 4 * sizeof(uint64_t));

    int rc = 0;
    for (unsigned d = 0; d < s->drive_count; d++) {
        lr_drive *dr = &s->drives[d];
        struct stat st;
        char other[64] = "";

        set_absent(s, d, 0);
        if (stat(dr->dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            fprintf(stderr,
                    "liveraid: WARNING: data directory %s (drive '%s') is "
                    "missing.  The drive is treated as missing: its %u "
                    "file(s) are read through parity, and nothing new is "
                    "put on it.\n", dr->dir, dr->name, nfiles[d]);
            set_absent(s, d, 1);
            continue;
        }

        switch (drive_marker_status(s, d, other)) {
        case LR_MARK_OK:
            break;

        case LR_MARK_UNREADABLE:
            fprintf(stderr,
                    "liveraid: WARNING: the marker of drive '%s' (%s%s) "
                    "cannot be read: %s.  The drive is treated as missing.\n",
                    dr->name, dr->dir, LR_DRIVE_MARKER, strerror(errno));
            set_absent(s, d, 1);
            break;

        case LR_MARK_NONE:
            if (nfiles[d] > 0) {
                fprintf(stderr,
                        "liveraid: WARNING: %s holds no liveraid marker, but "
                        "drive '%s' has %u file(s).  Is its disk mounted "
                        "there?  The drive is treated as missing: its files "
                        "are read through parity, and nothing new is put on "
                        "it.  Mount the disk and remount the array, or "
                        "rebuild the drive onto a replacement.\n",
                        dr->dir, dr->name, nfiles[d]);
                set_absent(s, d, 1);
                break;
            }
            if (!init_new)
                break;
            if (drive_write_marker(s, d) != 0) {
                fprintf(stderr,
                        "liveraid: WARNING: cannot write the marker for drive "
                        "'%s' (%s%s): %s.  The drive is treated as missing.\n",
                        dr->name, dr->dir, LR_DRIVE_MARKER, strerror(errno));
                set_absent(s, d, 1);
                break;
            }
            if (initialised)
                initialised[d / 64] |= 1ull << (d % 64);
            break;

        case LR_MARK_OTHER_DRIVE:
            fprintf(stderr,
                    "liveraid: %s is configured as drive '%s' but holds the "
                    "marker of drive '%s' of this array.  Were two disks "
                    "mounted at each other's places?  Fix the mounts (or the "
                    "`data` lines) and try again.\n",
                    dr->dir, dr->name, other);
            rc = -1;
            break;

        case LR_MARK_OTHER_ARRAY:
            if (!s->content_loaded)
                fprintf(stderr,
                        "liveraid: no content file was found, but %s (drive "
                        "'%s') holds the marker of an existing array.  Is the "
                        "disk holding the content file mounted?  To start a "
                        "new, empty array remove %s%s first.\n",
                        dr->dir, dr->name, dr->dir, LR_DRIVE_MARKER);
            else
                fprintf(stderr,
                        "liveraid: %s (drive '%s') belongs to another liveraid "
                        "array.  If that array is gone and the disk is to be "
                        "reused, remove %s%s and try again.\n",
                        dr->dir, dr->name, dr->dir, LR_DRIVE_MARKER);
            rc = -1;
            break;

        default:
            fprintf(stderr,
                    "liveraid: %s%s is not a liveraid drive marker.  Move it "
                    "out of the way and try again.\n", dr->dir,
                    LR_DRIVE_MARKER);
            rc = -1;
            break;
        }
    }
    s->markers_checked = 1;
    if (rc == 0)
        drive_sweep_gone(s);
    return rc;
}

/* Remove the directory tree at real on drive d, deepest first, as long as
 * it holds nothing but directories.  0: removed; 2: nothing was there; 1:
 * something else is in it (a file the array does not know of), which stays
 * with the directories above it; -1: the drive could not be asked. */
static int remove_dir_tree(lr_state *s, unsigned d, const char *real)
{
    char  *names = NULL;
    size_t len   = 0;
    if (dc_list_dir(s, d, real, &names, &len) != 0)
        return errno == ENOENT ? 2 : errno == ENOTDIR ? 1 : -1;

    int rc = 0;
    size_t rl = strlen(real);
    for (size_t off = 0; off < len && rc >= 0; ) {
        unsigned char type = (unsigned char)names[off];
        const char   *name = names + off + 1;
        off += strlen(name) + 2;
        size_t nl = strlen(name);
        char *sub = malloc(rl + nl + 2);        /* not on the stack: a deep
                                                 * tree would use it up */
        if (!sub || rl + nl + 1 >= PATH_MAX) {
            free(sub);
            rc = sub ? 1 : -1;
            continue;
        }
        memcpy(sub, real, rl);
        sub[rl] = '/';
        memcpy(sub + rl + 1, name, nl + 1);
        if (type == DT_UNKNOWN) {
            struct stat st;
            if (dc_lstat(s, d, sub, &st) != 0)
                type = errno == ENOENT ? DT_DIR : DT_UNKNOWN;
            else
                type = S_ISDIR(st.st_mode) ? DT_DIR : DT_REG;
            if (type == DT_UNKNOWN) {
                free(sub);
                rc = -1;
                continue;
            }
        }
        if (type != DT_DIR) {
            rc = 1;
        } else {
            int r = remove_dir_tree(s, d, sub);
            if (r < 0 || r == 1)
                rc = r;
        }
        free(sub);
    }
    free(names);
    if (rc != 0)
        return rc;
    if (dc_rmdir(s, d, real) != 0)
        return errno == ENOENT ? 0 : errno == ENOTEMPTY || errno == EEXIST ? 1 : -1;
    return 0;
}

unsigned drive_sweep_gone(lr_state *s)
{
    unsigned removed = 0;
    pthread_rwlock_wrlock(&s->state_lock);
    for (unsigned i = 0; i < s->gone_count; ) {
        lr_gone *g = &s->gone[i];
        unsigned d = g->drive;
        if (d < s->drive_count && state_drive_absent(s, d)) {
            i++;
            continue;
        }
        /* Wanted again, by records the inserts could not tell about (an
         * index that memory ran out for counts as wanted). */
        if (d >= s->drive_count || state_find_dir(s, g->vpath) ||
            state_dir_below(s, g->vpath) != 0) {
            state_drop_gone(s, i);
            continue;
        }
        char real[PATH_MAX];
        const char *rel = g->vpath[0] == '/' ? g->vpath + 1 : g->vpath;
        if (snprintf(real, sizeof(real), "%s%s", s->drives[d].dir, rel)
                >= (int)sizeof(real)) {
            state_drop_gone(s, i);
            continue;
        }
        int r = remove_dir_tree(s, d, real);
        if (r < 0) {            /* the drive did not answer: another time */
            i++;
            continue;
        }
        if (r == 0)
            removed++;
        else if (r == 1)
            fprintf(stderr, "liveraid: %s was removed while drive '%s' was "
                            "missing; on the drive it holds files the array "
                            "does not know of, which are left where they "
                            "are (import them, or remove them there)\n",
                    g->vpath, s->drives[d].name);
        state_drop_gone(s, i);
    }
    pthread_rwlock_unlock(&s->state_lock);
    if (removed)
        fprintf(stderr, "liveraid: removed %u director%s from drives that "
                        "were missing when %s removed through the mount\n",
                removed, removed == 1 ? "y" : "ies",
                removed == 1 ? "it was" : "they were");
    return removed;
}

int drive_usable(lr_state *s, unsigned d)
{
    if (!s->markers_checked)
        return 1;
    if (state_drive_absent(s, d))
        return 0;

    char path[PATH_MAX + 32];
    struct stat st;
    marker_path(s, d, path, sizeof(path));
    if (dc_lstat(s, d, path, &st) == 0)
        return 1;
    if (state_drive_absent(s, d))
        return 0;               /* it timed out: hung, not missing */

    set_absent(s, d, 1);
    fprintf(stderr,
            "liveraid: WARNING: drive '%s' has lost its marker (%s): its disk "
            "was unmounted or failed.  Treated as missing from now on.\n",
            s->drives[d].name, path);
    return 0;
}

unsigned drive_recheck_absent(lr_state *s)
{
    if (!s->markers_checked)
        return 0;
    unsigned back = 0;
    for (unsigned d = 0; d < s->drive_count; d++) {
        if (!__atomic_load_n(&s->drives[d].absent, __ATOMIC_RELAXED))
            continue;
        if (drive_marker_status(s, d, NULL) != LR_MARK_OK)
            continue;
        set_absent(s, d, 0);
        fprintf(stderr, "liveraid: drive '%s' (%s) is back\n",
                s->drives[d].name, s->drives[d].dir);
        back++;
    }
    if (back)
        drive_sweep_gone(s);
    return back;
}

int drive_prepare_rebuild(lr_state *s, unsigned d, int force_init, char *why)
{
    lr_drive *dr = &s->drives[d];
    char other[64] = "";
    struct stat st;

    if (stat(dr->dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(why, 256, "%s does not exist; mount the replacement disk "
                           "there first", dr->dir);
        return -1;
    }
    switch (drive_marker_status(s, d, other)) {
    case LR_MARK_OK:
        return 0;
    case LR_MARK_NONE:
        break;
    case LR_MARK_OTHER_DRIVE:
        snprintf(why, 256, "%s holds the marker of drive '%s'", dr->dir, other);
        return -1;
    case LR_MARK_OTHER_ARRAY:
        snprintf(why, 256, "%s belongs to another liveraid array", dr->dir);
        return -1;
    case LR_MARK_UNREADABLE:
        snprintf(why, 256, "the marker in %s cannot be read: %s", dr->dir,
                 strerror(errno));
        return -1;
    default:
        snprintf(why, 256, "%s%s is not a liveraid drive marker", dr->dir,
                 LR_DRIVE_MARKER);
        return -1;
    }

    /* No marker: a new disk, or the directory a disk should be mounted on.
     * Writing a whole drive into the second would fill the filesystem
     * underneath and leave a copy that is later taken for the drive. */
    if (!force_init && drive_is_mountpoint(s, d) != 1) {
        snprintf(why, 256, "%s has no liveraid marker and is not a mount "
                           "point: is the replacement disk mounted there?  If "
                           "it is meant to be a plain directory, pass -i",
                 dr->dir);
        return -1;
    }
    if (drive_write_marker(s, d) != 0) {
        snprintf(why, 256, "cannot write the marker in %s: %s", dr->dir,
                 strerror(errno));
        return -1;
    }
    fprintf(stderr, "liveraid: wrote the marker of drive '%s' in %s\n",
            dr->name, dr->dir);
    return 0;
}

/* Create every directory of path (a real path under drive d's root) from
 * just below the root up to and including path itself, each with the mode
 * and owner of its record if it has one.  Takes state_lock (read). */
static int make_dirs(lr_state *s, unsigned d, char *path)
{
    const char *root = s->drives[d].dir;           /* ends in '/' */
    size_t rl = strlen(root);
    for (char *p = path + rl; ; p++) {
        if (*p != '/' && *p != '\0')
            continue;
        char c = *p;
        *p = '\0';
        if (p > path + rl) {
            /* The vpath of this directory starts at the root's '/'. */
            pthread_rwlock_rdlock(&s->state_lock);
            lr_dir *rec = state_find_dir(s, path + rl - 1);
            mode_t mode = rec ? rec->mode : 0755;
            uid_t  uid  = rec ? rec->uid : 0;
            gid_t  gid  = rec ? rec->gid : 0;
            pthread_rwlock_unlock(&s->state_lock);
            if (mkdir(path, (mode & 07777) | 0700) == 0) {
                if (rec) {
                    /* owner first: chown can clear setgid */
                    if (lchown(path, uid, gid) != 0) { /* best effort */ }
                    chmod(path, (mode & 07777) | 0700);
                }
            } else if (errno != EEXIST) {
                *p = c;
                return -1;
            }
        }
        if (c == '\0')
            break;
        *p = c;
    }
    return 0;
}

int drive_mkdirs(lr_state *s, unsigned d, const char *real_path)
{
    const char *root = s->drives[d].dir;           /* ends in '/' */
    size_t rl = strlen(root);
    if (strncmp(real_path, root, rl) != 0) {
        errno = EINVAL;
        return -1;
    }
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", real_path) >= (int)sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    char *slash = strrchr(tmp, '/');
    if (!slash || (size_t)(slash - tmp) < rl)
        return 0;                                   /* parent is the root */
    *slash = '\0';
    return make_dirs(s, d, tmp);
}

int drive_restore_dirs(lr_state *s, unsigned d)
{
    typedef struct { char vpath[PATH_MAX]; time_t sec; long nsec; } want_t;
    want_t *want = NULL;
    size_t  n = 0, cap = 0;
    int     made = 0;

    pthread_rwlock_rdlock(&s->state_lock);
    for (lr_list_node *node = lr_list_head(&s->dir_list); node; node = node->next) {
        lr_dir *rec = (lr_dir *)node->data;
        int backed = 0;
        for (unsigned i = 0; i < s->drive_count && !backed; i++) {
            char real[PATH_MAX + 1];
            struct stat st;
            if (state_drive_absent(s, i))
                continue;
            snprintf(real, sizeof(real), "%s%s", s->drives[i].dir, rec->vpath + 1);
            backed = dc_lstat(s, i, real, &st) == 0 && S_ISDIR(st.st_mode);
        }
        if (backed)
            continue;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 16;
            want_t *g = realloc(want, nc * sizeof(want_t));
            if (!g)
                break;
            want = g;
            cap  = nc;
        }
        snprintf(want[n].vpath, PATH_MAX, "%s", rec->vpath);
        want[n].sec  = rec->mtime_sec;
        want[n].nsec = rec->mtime_nsec;
        n++;
    }
    pthread_rwlock_unlock(&s->state_lock);

    for (size_t k = 0; k < n; k++) {
        char real[PATH_MAX + 1];
        if (snprintf(real, sizeof(real), "%s%s", s->drives[d].dir,
                     want[k].vpath + 1) >= (int)sizeof(real) - 1 ||
            make_dirs(s, d, real) != 0)
            continue;
        made++;
    }
    /* Times last: making a directory inside another changes the outer
     * one's mtime. */
    for (size_t k = n; k-- > 0; ) {
        char real[PATH_MAX + 1];
        snprintf(real, sizeof(real), "%s%s", s->drives[d].dir, want[k].vpath + 1);
        struct timespec ts[2] = { { want[k].sec, want[k].nsec },
                                  { want[k].sec, want[k].nsec } };
        utimensat(AT_FDCWD, real, ts, AT_SYMLINK_NOFOLLOW);
    }
    free(want);
    return made;
}

int drive_block_is_zero(const void *buf, size_t n)
{
    const unsigned char *b = buf;
    return n == 0 || (b[0] == 0 && memcmp(b, b + 1, n - 1) == 0);
}

int drive_open_temp(const char *real_path, char *tmp, size_t tmp_sz)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", real_path);
    if (snprintf(tmp, tmp_sz, "%s/" LR_REBUILD_PREFIX "XXXXXX", dirname(dir))
            >= (int)tmp_sz) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return mkostemp(tmp, O_CLOEXEC);
}

static int add_reserved(lr_state *s, const char *vpath)
{
    if (drive_is_reserved(s, vpath))
        return 0;
    char **grown = realloc(s->reserved, (s->nreserved + 1) * sizeof(char *));
    if (!grown)
        return -1;
    s->reserved = grown;
    if (!(s->reserved[s->nreserved] = strdup(vpath)))
        return -1;
    s->nreserved++;
    return 0;
}

/* realpath of the directory, plus the last component as given. */
static int canonical_file(const char *path, char *out, size_t out_sz)
{
    char dir[PATH_MAX + 32], base[PATH_MAX + 32], real[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    snprintf(base, sizeof(base), "%s", path);
    if (!realpath(dirname(dir), real))
        return -1;
    const char *name = basename(base);
    return snprintf(out, out_sz, "%s/%s", strcmp(real, "/") ? real : "", name)
           >= (int)out_sz ? -1 : 0;
}

int drive_compute_reserved(lr_state *s)
{
    static const char *const suffix[] = {
        "", ".tmp", ".bitmap", ".bitmap.tmp", ".ctrl", ".lock", ".log"
    };
    char roots[LR_DRIVE_MAX][PATH_MAX];
    for (unsigned d = 0; d < s->drive_count; d++)
        if (!realpath(s->drives[d].dir, roots[d]))
            roots[d][0] = '\0';

    if (add_reserved(s, "/" LR_DRIVE_MARKER) != 0 ||
        add_reserved(s, "/" LR_DRIVE_MARKER ".tmp") != 0)
        return -1;

    /* Every content path with the files kept beside it, the checksum
     * files beside the first (one per drive), and the parity files. */
    unsigned nc = s->cfg.content_count * 7;
    unsigned n  = nc + s->drive_count + s->cfg.parity_levels;
    for (unsigned k = 0; k < n; k++) {
        char path[PATH_MAX + 32], canon[PATH_MAX + 32];
        if (k < nc)
            snprintf(path, sizeof(path), "%s%s", s->cfg.content_paths[k / 7],
                     suffix[k % 7]);
        else if (k < nc + s->drive_count)
            snprintf(path, sizeof(path), "%s.sums.%u",
                     s->cfg.content_paths[0], k - nc + 1);
        else
            snprintf(path, sizeof(path), "%s",
                     s->cfg.parity_path[k - nc - s->drive_count]);
        if (canonical_file(path, canon, sizeof(canon)) != 0)
            continue;
        for (unsigned d = 0; d < s->drive_count; d++) {
            size_t rl = strlen(roots[d]);
            if (rl == 0)
                continue;
            if (rl == 1)                     /* a drive at "/" */
                rl = 0;
            if (strncmp(canon, roots[d], rl) == 0 && canon[rl] == '/' &&
                add_reserved(s, canon + rl) != 0)
                return -1;
        }
    }
    return 0;
}

int drive_is_reserved(const lr_state *s, const char *vpath)
{
    for (unsigned i = 0; i < s->nreserved; i++)
        if (strcmp(s->reserved[i], vpath) == 0)
            return 1;
    return 0;
}
