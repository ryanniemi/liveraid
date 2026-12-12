#include "import.h"
#include "dcall.h"
#include "drive.h"
#include "journal.h"
#include "intent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>

int import_path_free(lr_state *s, const char *vpath)
{
    if (state_find_file(s, vpath) || state_find_symlink(s, vpath) ||
        state_find_dir(s, vpath))
        return 0;
    /* A path under a file or symlink cannot be a separate entry. */
    char prefix[PATH_MAX];
    snprintf(prefix, sizeof(prefix), "%s", vpath);
    for (char *p = strrchr(prefix, '/'); p && p > prefix; p = strrchr(prefix, '/')) {
        *p = '\0';
        if (state_find_file(s, prefix) || state_find_symlink(s, prefix))
            return 0;
    }
    return 1;
}

lr_file *import_adopt_file(lr_state *s, unsigned d, const char *vpath,
                           const char *real, const struct stat *st)
{
    lr_file *f = lr_file_new(s, d, vpath);     /* real path: d's dir + vpath */
    if (!f)
        return NULL;

    uint64_t blocks64 = blocks_for_size64((uint64_t)st->st_size, s->cfg.block_size);
    if (blocks64 > LR_MAX_FILE_BLOCKS) {
        lr_file_free(f);
        return NULL;
    }
    uint32_t blocks = (uint32_t)blocks64;
    uint32_t pos    = blocks ? alloc_positions(&s->drives[d].pos_alloc, blocks) : 0;
    if (blocks > 0 && pos == UINT32_MAX) {
        lr_file_free(f);
        return NULL;
    }

    f->size             = st->st_size;
    f->block_count      = blocks;
    f->parity_pos_start = pos;
    f->mode             = st->st_mode;
    f->uid              = st->st_uid;
    f->gid              = st->st_gid;
    f->mtime_sec        = st->st_mtim.tv_sec;
    f->mtime_nsec       = st->st_mtim.tv_nsec;

    /* Parity is computed by reading the real file, as liveraid's user. */
    if ((st->st_mode & 0600) != 0600)
        dc_chmod(s, d, real, (st->st_mode & 07777) | 0600);

    state_insert_file(s, f);
    state_index_update(s, f, 0, 0);
    if (blocks > 0 && s->journal)
        journal_mark_dirty_range(s->journal, d, pos, blocks);
    intent_log_file(s, f);
    return f;
}

typedef struct {
    lr_state         *s;
    unsigned          d;
    int               live;
    dev_t             dev;
    lr_import_result *r;
    int               oom;
} walk_ctx;

static void adopt_symlink(walk_ctx *w, const char *vpath, const char *real,
                          const struct stat *st)
{
    lr_state *s = w->s;
    char target[PATH_MAX];
    ssize_t n = w->live ? dc_readlink(s, w->d, real, target, sizeof(target) - 1)
                        : readlink(real, target, sizeof(target) - 1);
    if (n < 0) {
        w->r->skipped++;
        return;
    }
    target[n] = '\0';

    lr_symlink *sl = lr_symlink_new(vpath, target);
    if (!sl) {
        w->oom = 1;
        return;
    }
    sl->mtime_sec  = st->st_mtim.tv_sec;
    sl->mtime_nsec = st->st_mtim.tv_nsec;
    sl->uid        = st->st_uid;
    sl->gid        = st->st_gid;

    /* The record replaces the real symlink: left in place, it would be
     * adopted again after the record is renamed or removed. */
    if ((w->live ? dc_unlink(s, w->d, real) : unlink(real)) != 0) {
        lr_symlink_free(sl);
        w->r->skipped++;
        return;
    }
    state_insert_symlink(s, sl);
    intent_log_symlink(s, sl);
    w->r->symlinks++;
}

/* A directory gets a record of its own, with the mode, owner and time it
 * has on the drive: like a file, it then keeps its inode number (see
 * LR_INO_ROOT) when it is renamed, rather than having one made from its
 * path. */
static void adopt_dir(walk_ctx *w, const char *vpath, const char *real,
                      const struct stat *st)
{
    lr_state *s = w->s;
    if (w->live)
        pthread_rwlock_wrlock(&s->state_lock);
    struct stat now = *st;
    if (import_path_free(s, vpath) &&
        (!w->live || (dc_lstat(s, w->d, real, &now) == 0 &&
                      S_ISDIR(now.st_mode)))) {
        lr_dir *dir = lr_dir_new(vpath);
        if (!dir) {
            w->oom = 1;
        } else {
            dir->mode       = now.st_mode;
            dir->uid        = now.st_uid;
            dir->gid        = now.st_gid;
            dir->mtime_sec  = now.st_mtim.tv_sec;
            dir->mtime_nsec = now.st_mtim.tv_nsec;
            state_insert_dir(s, dir);
            intent_log_dir(s, dir);
        }
    }
    if (w->live)
        pthread_rwlock_unlock(&s->state_lock);
}

static void walk(walk_ctx *w, char *real, size_t real_len,
                 char *vpath, size_t vpath_len)
{
    lr_state *s = w->s;
    DIR *dp = opendir(real);
    if (!dp)
        return;

    struct dirent *de;
    while (!w->oom && (de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if (strncmp(name, ".fuse_hidden", 12) == 0)
            continue;

        size_t nl = strlen(name);
        if (real_len + 1 + nl >= PATH_MAX || vpath_len + 1 + nl >= PATH_MAX) {
            w->r->skipped++;
            continue;
        }
        /* real ends in '/' at the drive root (drive dirs do), not below */
        size_t rl = real_len;
        if (real[rl - 1] != '/')
            real[rl++] = '/';
        memcpy(real + rl, name, nl + 1);
        vpath[vpath_len] = '/';
        memcpy(vpath + vpath_len + 1, name, nl + 1);

        struct stat st;
        if (lstat(real, &st) != 0 || st.st_dev != w->dev ||
            drive_is_reserved(s, vpath))
            goto next;

        if (strncmp(name, LR_REBUILD_PREFIX, strlen(LR_REBUILD_PREFIX)) == 0) {
            /* An interrupted rebuild's temp file is never data; while
             * mounted a rebuild may be writing it. */
            if (!w->live && S_ISREG(st.st_mode) && unlink(real) == 0)
                w->r->temps_removed++;
            goto next;
        }

        if (S_ISDIR(st.st_mode)) {
            adopt_dir(w, vpath, real, &st);
            if (!w->oom)
                walk(w, real, rl + nl, vpath, vpath_len + 1 + nl);
            goto next;
        }
        if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
            w->r->skipped++;
            goto next;
        }

        if (w->live)
            pthread_rwlock_wrlock(&s->state_lock);
        if (import_path_free(s, vpath)) {
            /* Still there, and still the same kind of thing?  Under the lock
             * nothing can create or remove it through the mount. */
            int still = 1;
            if (w->live) {
                struct stat now;
                still = dc_lstat(s, w->d, real, &now) == 0 &&
                        (now.st_mode & S_IFMT) == (st.st_mode & S_IFMT);
                if (still)
                    st = now;
            }
            if (!still)
                ;
            else if (S_ISREG(st.st_mode)) {
                if (import_adopt_file(s, w->d, vpath, real, &st))
                    w->r->files++;
                else
                    w->oom = 1;
            } else {
                adopt_symlink(w, vpath, real, &st);
            }
        } else {
            lr_file *f = state_find_file(s, vpath);
            if (!f || f->drive_idx != w->d) {
                w->r->skipped++;
                fprintf(stderr, "liveraid: import: %s on drive '%s' is not "
                                "adopted: the name is taken%s\n", vpath,
                        s->drives[w->d].name,
                        f ? " by a file on another drive" : "");
            }
        }
        if (w->live)
            pthread_rwlock_unlock(&s->state_lock);
next:
        real[real_len] = '\0';
        vpath[vpath_len] = '\0';
    }
    closedir(dp);
}

int import_untracked(lr_state *s, const uint64_t drive_mask[4],
                     const char *subtree, int live, lr_import_result *r)
{
    memset(r, 0, sizeof(*r));
    const char *rel = subtree[0] == '/' ? subtree + 1 : subtree;

    for (unsigned d = 0; d < s->drive_count; d++) {
        if (!(drive_mask[d / 64] & (1ull << (d % 64))) || state_drive_absent(s, d))
            continue;

        struct stat rst;             /* the drive's filesystem (follows a
                                      * drive directory that is a symlink) */
        if (stat(s->drives[d].dir, &rst) != 0)
            continue;

        char real[PATH_MAX], vpath[PATH_MAX];
        if (snprintf(real, sizeof(real), "%s%s", s->drives[d].dir, rel)
                >= (int)sizeof(real))
            continue;
        /* vpath of the directory without a trailing '/': "" for the root */
        snprintf(vpath, sizeof(vpath), "%s", strcmp(subtree, "/") ? subtree : "");

        walk_ctx w = { s, d, live, rst.st_dev, r, 0 };

        /* The directory the walk starts from, and those above it, get
         * records as the ones below it do (adopt_dir). */
        for (size_t k = 1; vpath[0] && !w.oom; k++) {
            if (vpath[k] != '/' && vpath[k] != '\0')
                continue;
            char save = vpath[k];
            vpath[k] = '\0';
            char upper[PATH_MAX];
            struct stat ust;
            if (snprintf(upper, sizeof(upper), "%s%s", s->drives[d].dir,
                         vpath + 1) < (int)sizeof(upper) &&
                (live ? dc_lstat(s, d, upper, &ust) : lstat(upper, &ust)) == 0 &&
                S_ISDIR(ust.st_mode) && ust.st_dev == rst.st_dev &&
                !drive_is_reserved(s, vpath))
                adopt_dir(&w, vpath, upper, &ust);
            vpath[k] = save;
            if (save == '\0')
                break;
        }
        if (w.oom)
            return -1;

        walk(&w, real, strlen(real), vpath, strlen(vpath));
        if (w.oom)
            return -1;
    }
    return 0;
}
