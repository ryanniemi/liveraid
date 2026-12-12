#define _GNU_SOURCE   /* accept4 */
#include "sums.h"
#include "ctrl.h"
#include "dcall.h"
#include "state.h"
#include "parity.h"
#include "journal.h"
#include "drive.h"
#include "import.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdarg.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>

/*--------------------------------------------------------------------
 * Send formatted string to the connection being served.
 * Returns -1 if the client has gone away (and remembers it: the command
 * in progress stops at its next check).
 *
 * MSG_NOSIGNAL: a client that disconnects must not raise SIGPIPE, whose
 * default action would kill the daemon with nothing saved.
 *------------------------------------------------------------------*/
/* A name as it goes into a reply line: backslash and newline escaped as in
 * the content file (\\ and \n), so a name cannot end the line it is on
 * or make another.  Returns a malloc'd string, or NULL. */
static char *reply_name(const char *name)
{
    size_t n = 0;
    for (const char *p = name; *p; p++)
        n += (*p == '\\' || *p == '\n') ? 2 : 1;
    char *out = malloc(n + 1), *o = out;
    if (!out)
        return NULL;
    for (const char *p = name; *p; p++) {
        if (*p == '\\')      { *o++ = '\\'; *o++ = '\\'; }
        else if (*p == '\n') { *o++ = '\\'; *o++ = 'n'; }
        else                 *o++ = *p;
    }
    *o = '\0';
    return out;
}

static int ctrl_send(lr_ctrl_conn *k, const char *fmt, ...)
{
    char buf[2 * PATH_MAX + 256];       /* an escaped name and the rest */
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return 0;
    if (n >= (int)sizeof(buf)) {
        /* Keep the line whole: a reply cut short still ends in a newline. */
        n = (int)sizeof(buf) - 1;
        buf[n - 1] = '\n';
    }
    if (k->dead)
        return -1;

    /* At unmount nothing waits on a client that does not read. */
    int flags = MSG_NOSIGNAL;
    if (__atomic_load_n(&k->ctrl->stop, __ATOMIC_ACQUIRE))
        flags |= MSG_DONTWAIT;
    for (int done = 0; done < n; ) {
        ssize_t w = send(k->fd, buf + done, (size_t)(n - done), flags);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            k->dead = 1;
            return -1;
        }
        done += (int)w;
    }
    return 0;
}

/* Should the command in progress give up?  Yes at unmount, and when its
 * client has gone: a failed reply says so, and so does the socket being
 * hung up (POLLHUP: closed for good, not just shut for writing, which a
 * client may do once it has sent its command). */
static int ctrl_cancelled(lr_ctrl_conn *k)
{
    if (__atomic_load_n(&k->ctrl->stop, __ATOMIC_ACQUIRE) || k->dead)
        return 1;
    struct pollfd pfd = { .fd = k->fd, .events = 0, .revents = 0 };
    if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR)))
        k->dead = 1;
    return k->dead;
}

/* Take the server's one slot for a long command (what: "a scrub", ...;
 * tag: the word status reports for it).  Refuses, with "error busy: ...",
 * while another connection holds it. */
static int ctrl_claim(lr_ctrl_conn *k, const char *what, const char *tag)
{
    lr_ctrl *c = k->ctrl;
    char cur[sizeof(c->busy)];
    pthread_mutex_lock(&c->conn_lock);
    int taken = c->busy[0] != '\0';
    if (taken)
        memcpy(cur, c->busy, sizeof(cur));
    else {
        snprintf(c->busy, sizeof(c->busy), "%s", what);
        snprintf(c->busy_tag, sizeof(c->busy_tag), "%s", tag);
    }
    pthread_mutex_unlock(&c->conn_lock);
    if (taken) {
        ctrl_send(k, "error busy: %s is running\n", cur);
        return -1;
    }
    return 0;
}

static void ctrl_release(lr_ctrl *c)
{
    pthread_mutex_lock(&c->conn_lock);
    c->busy[0] = '\0';
    c->busy_tag[0] = '\0';
    pthread_mutex_unlock(&c->conn_lock);
}

/* Are a and b the same directory?  The same path but for trailing slashes,
 * or two paths that resolve to the same place. */
static int same_dir(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    while (la > 1 && a[la - 1] == '/') la--;
    while (lb > 1 && b[lb - 1] == '/') lb--;
    if (la == lb && memcmp(a, b, la) == 0)
        return 1;
    char ra[PATH_MAX], rb[PATH_MAX];
    return realpath(a, ra) && realpath(b, rb) && strcmp(ra, rb) == 0;
}

/*--------------------------------------------------------------------
 * Rebuild one file from parity while the filesystem is live.
 *
 * Looks up the file under rdlock, checks that it is not currently
 * open (open_count == 0), snapshots its metadata, then recovers
 * block-by-block into a temporary file.  Before that file is renamed into
 * place the record is checked again, under the write lock: if the file was
 * opened, written, truncated, renamed or removed in the meantime the
 * reconstruction is of something older, and is thrown away.
 *
 * Returns:
 *   0   — file rebuilt successfully
 *   1   — file skipped (busy or gone)
 *   2   — gave up: the client went away or the filesystem is unmounting
 *  -1   — rebuild failed (error sent to conn)
 *------------------------------------------------------------------*/
/* Is vpath still the record a rebuild took its snapshot of (f), unopened
 * and unchanged?  Every open, write, truncate and attribute change bumps
 * change_seq; unlink and rename take the record away from vpath.  Caller
 * holds state_lock. */
static int rebuild_same(lr_state *s, const char *vpath, const lr_file *f,
                        unsigned drive_idx, uint32_t change_seq,
                        uint32_t pos_start, uint32_t block_count,
                        int64_t file_size)
{
    lr_file *now = state_find_file(s, vpath);
    return now == f && now->drive_idx == drive_idx &&
           now->open_count == 0 && now->change_seq == change_seq &&
           now->parity_pos_start == pos_start &&
           now->block_count == block_count && now->size == file_size;
}

static int live_rebuild_one_file(lr_ctrl_conn *k,
                                  unsigned drive_idx, const char *vpath,
                                  const char *shown, int overwrite)
{
    lr_state *s = k->ctrl->state;
    uint32_t bs = s->cfg.block_size;

    /* --- Snapshot metadata under rdlock; check open_count --- */
    pthread_rwlock_rdlock(&s->state_lock);
    lr_file *f = state_find_file(s, vpath);
    if (!f || f->drive_idx != drive_idx) {
        pthread_rwlock_unlock(&s->state_lock);
        return 1;   /* gone or moved to another drive — skip silently */
    }
    if (f->open_count > 0) {
        pthread_rwlock_unlock(&s->state_lock);
        ctrl_send(k, "skip %s busy\n", shown);
        return 1;
    }

    char     real_path[PATH_MAX];
    uint32_t pos_start   = f->parity_pos_start;
    uint32_t block_count = f->block_count;
    int64_t  file_size   = f->size;
    mode_t   mode        = f->mode;
    uid_t    uid         = f->uid;
    gid_t    gid         = f->gid;
    time_t   mtime_sec   = f->mtime_sec;
    long     mtime_nsec  = f->mtime_nsec;
    uint32_t change_seq  = f->change_seq;
    snprintf(real_path, sizeof(real_path), "%s", f->real_path);
    pthread_rwlock_unlock(&s->state_lock);

    /* A file that is there is left alone unless asked otherwise. */
    struct stat st;
    if (!overwrite && lstat(real_path, &st) == 0) {
        ctrl_send(k, "skip %s present\n", shown);
        return 1;
    }

    /* --- Create parent dirs --- */
    if (drive_mkdirs(s, drive_idx, real_path) != 0) {
        ctrl_send(k, "fail %s cannot create its directory: %s\n",
                  shown, strerror(errno));
        return -1;
    }

    /* --- Open the output file ---
     * The file is built under a temporary name and renamed into place once
     * complete: a file that is still there is not destroyed by a rebuild
     * that fails, and nothing ever sees a partly written file. */
    char tmp_path[PATH_MAX + 32];
    int fd = drive_open_temp(real_path, tmp_path, sizeof(tmp_path));
    if (fd < 0) {
        ctrl_send(k, "fail %s cannot create: %s\n", shown, strerror(errno));
        return -1;
    }
    fchmod(fd, (mode ? (mode & 07777) : 0644) | 0600);

    void *block_buf = malloc(bs);
    if (!block_buf) {
        close(fd);
        unlink(tmp_path);
        ctrl_send(k, "fail %s out of memory\n", shown);
        return -1;
    }

    /* --- Recover blocks --- */
    int ok = 1;
    int gave_up = 0;
    int moved = 0;
    for (uint32_t blk = 0; blk < block_count; blk++) {
        uint32_t pos = pos_start + blk;

        if (ctrl_cancelled(k)) {
            gave_up = 1;
            ok = 0;
            break;
        }

        /* write_lock: no write to another drive may land between the check
         * that parity is current and the reads that decode with it. */
        pthread_rwlock_wrlock(&s->write_lock);
        pthread_rwlock_rdlock(&s->state_lock);
        int rc = parity_recover_block(s, drive_idx, pos, block_buf);
        pthread_rwlock_unlock(&s->state_lock);
        pthread_rwlock_unlock(&s->write_lock);

        if (rc != 0) {
            /* A file renamed, removed or written since the snapshot (its
             * real file looked missing because it was being moved) can fail
             * here, its positions waiting for the drain: not a failure of
             * this rebuild. */
            pthread_rwlock_rdlock(&s->state_lock);
            moved = !rebuild_same(s, vpath, f, drive_idx, change_seq,
                                  pos_start, block_count, file_size);
            pthread_rwlock_unlock(&s->state_lock);
            if (moved) {
                ok = 0;
                break;
            }
            ctrl_send(k, rc == LR_RECOVER_STALE
                                ? "fail %s parity not current at block %u\n"
                                : rc == LR_RECOVER_BAD
                                ? "fail %s checksum mismatch at block %u\n"
                                : "fail %s parity error at block %u\n",
                      shown, blk);
            ok = 0;
            break;
        }

        size_t write_len = bs;
        if (blk == block_count - 1 && file_size > 0) {
            size_t tail = (size_t)(file_size % bs);
            if (tail != 0)
                write_len = tail;
        }

        if (drive_block_is_zero(block_buf, write_len))
            continue;                   /* left a hole: sparse stays sparse */
        ssize_t n = pwrite(fd, block_buf, write_len, (off_t)blk * bs);
        if (n != (ssize_t)write_len) {
            ctrl_send(k, "fail %s write error at block %u: %s\n",
                      shown, blk, strerror(errno));
            ok = 0;
            break;
        }
    }
    if (ok && ftruncate(fd, (off_t)file_size) != 0) {
        ctrl_send(k, "fail %s cannot set its size: %s\n", shown, strerror(errno));
        ok = 0;
    }

    free(block_buf);

    /* The data must be on disk before the file takes the place of whatever
     * is there now. */
    if (ok && fsync(fd) != 0) {
        ctrl_send(k, "fail %s fsync: %s\n", shown, strerror(errno));
        ok = 0;
    }
    if (close(fd) != 0 && ok) {
        ctrl_send(k, "fail %s close: %s\n", shown, strerror(errno));
        ok = 0;
    }

    if (!ok) {
        unlink(tmp_path);
        if (moved) {
            ctrl_send(k, "skip %s busy\n", shown);
            return 1;
        }
        return gave_up ? 2 : -1;
    }

    /* --- Restore metadata ---
     * Owner first (best effort, it needs root): a change of owner clears
     * setuid/setgid.  The mode is widened so liveraid can always read and
     * write the file; the recorded mode is what the mount reports. */
    int chown_rc = lchown(tmp_path, uid, gid);
    (void)chown_rc;
    /* Only a mode of 0 is unknown: 000 permissions are what the owner set. */
    if (mode)
        chmod(tmp_path, (mode & 07777) | 0600);
    if (mtime_sec != 0) {
        struct timespec ts[2];
        ts[0].tv_sec  = mtime_sec;  ts[0].tv_nsec = mtime_nsec;
        ts[1].tv_sec  = mtime_sec;  ts[1].tv_nsec = mtime_nsec;
        utimensat(AT_FDCWD, tmp_path, ts, 0);
    }

    /* Is this still the file that was reconstructed?  Every open, write,
     * truncate and attribute change bumps change_seq, and all of them (and
     * unlink and rename) take state_lock for writing, so holding it here
     * makes the check and the rename one step. */
    pthread_rwlock_wrlock(&s->state_lock);
    int same = rebuild_same(s, vpath, f, drive_idx, change_seq, pos_start,
                            block_count, file_size);
    int rename_errno = 0;
    if (same && dc_rename(s, drive_idx, tmp_path, real_path) != 0)
        rename_errno = errno;
    pthread_rwlock_unlock(&s->state_lock);

    if (!same) {
        unlink(tmp_path);
        ctrl_send(k, "skip %s busy\n", shown);
        return 1;
    }
    if (rename_errno) {
        ctrl_send(k, "fail %s cannot rename into place: %s\n",
                  shown, strerror(rename_errno));
        unlink(tmp_path);
        return -1;
    }

    ctrl_send(k, "ok %s\n", shown);
    return 0;
}

static void free_paths(char **v, unsigned n)
{
    for (unsigned i = 0; v && i < n; i++)
        free(v[i]);
    free(v);
}

/*--------------------------------------------------------------------
 * Rebuild all files on drive_name; stream progress to conn.
 *------------------------------------------------------------------*/
static void live_do_rebuild(lr_ctrl_conn *k, const char *args, int overwrite)
{
    lr_ctrl  *c = k->ctrl;
    lr_state *s = c->state;

    /* "DRIVE [init] [dir=PATH]": drive names hold no spaces; PATH, the
     * drive's directory in the client's config, is the rest of the line. */
    char drive_name[64] = "";
    const char *dir = NULL;
    int  force_init = 0, bad = 0;
    {
        const char *p = args;
        while (*p == ' ') p++;
        size_t n = strcspn(p, " ");
        if (n == 0 || n >= sizeof(drive_name))
            bad = 1;
        else
            memcpy(drive_name, p, n);
        p += n;
        while (*p == ' ') p++;
        if (strncmp(p, "init", 4) == 0 && (p[4] == ' ' || p[4] == '\0')) {
            force_init = 1;
            p += 4;
            while (*p == ' ') p++;
        }
        if (strncmp(p, "dir=", 4) == 0 && p[4])
            dir = p + 4;
        else if (*p)
            bad = 1;
    }
    if (bad) {
        ctrl_send(k, "error usage: rebuild DRIVE [init] [dir=PATH]\n");
        return;
    }

    /* --- Find drive index under rdlock --- */
    pthread_rwlock_rdlock(&s->state_lock);
    unsigned drive_idx = (unsigned)-1;
    for (unsigned i = 0; i < s->drive_count; i++) {
        if (strcmp(s->drives[i].name, drive_name) == 0) {
            drive_idx = i;
            break;
        }
    }
    if (drive_idx == (unsigned)-1) {
        pthread_rwlock_unlock(&s->state_lock);
        ctrl_send(k, "error drive '%s' not found\n", drive_name);
        return;
    }
    /* The files go where this process has the drive, whatever the client's
     * config says: a drive moved in the config is not moved here until the
     * array is mounted again. */
    if (dir && !same_dir(dir, s->drives[drive_idx].dir)) {
        char here[PATH_MAX];
        snprintf(here, sizeof(here), "%s", s->drives[drive_idx].dir);
        pthread_rwlock_unlock(&s->state_lock);
        ctrl_send(k, "error drive '%s' is at %s in the mounted array, not at "
                     "%s as the config says: unmount, mount with the new "
                     "config, then rebuild\n", drive_name, here, dir);
        return;
    }

    /* Count files on this drive and snapshot their vpaths */
    unsigned total = 0;
    lr_list_node *node = lr_list_head(&s->file_list);
    while (node) {
        lr_file *f = (lr_file *)node->data;
        if (f->drive_idx == drive_idx)
            total++;
        node = node->next;
    }

    /* Each path at its own length: a drive of a million files must not
     * need gigabytes here. */
    char **vpaths = NULL;
    int    oom = 0;
    if (total > 0) {
        vpaths = calloc(total, sizeof(*vpaths));
        unsigned idx = 0;
        node = lr_list_head(&s->file_list);
        while (vpaths && node && idx < total) {
            lr_file *f = (lr_file *)node->data;
            if (f->drive_idx == drive_idx && !(vpaths[idx++] = strdup(f->vpath))) {
                oom = 1;
                break;
            }
            node = node->next;
        }
        oom |= !vpaths;
        total = idx;
    }
    pthread_rwlock_unlock(&s->state_lock);
    if (oom) {
        free_paths(vpaths, total);
        ctrl_send(k, "error out of memory\n");
        return;
    }

    char what[96], tag[80];
    snprintf(what, sizeof(what), "a rebuild of drive %s", drive_name);
    snprintf(tag, sizeof(tag), "rebuild:%s", drive_name);
    if (ctrl_claim(k, what, tag) != 0) {
        free_paths(vpaths, total);
        return;
    }

    /* Is the disk at the drive's directory this drive's (or a new one)? */
    char why[256];
    if (drive_prepare_rebuild(s, drive_idx, force_init, why) != 0) {
        free_paths(vpaths, total);
        ctrl_release(c);
        ctrl_send(k, "error refusing to write to drive '%s': %s\n",
                  drive_name, why);
        return;
    }

    /* Bring parity up to date before decoding with it.  Positions that
     * cannot be updated stay stale and are refused by the recovery. */
    if (s->journal)
        journal_flush(s->journal);

    /* Directories whose only copy was on this drive. */
    drive_restore_dirs(s, drive_idx);

    ctrl_send(k, "progress 0 %u (starting)\n", total);

    unsigned rebuilt = 0, failed = 0, skipped = 0;
    int stopped = 0;
    for (unsigned i = 0; i < total; i++) {
        if (ctrl_cancelled(k)) {
            stopped = 1;
            break;
        }
        char *shown = reply_name(vpaths[i]);
        ctrl_send(k, "progress %u %u %s\n", i + 1, total,
                  shown ? shown : "(a file)");
        int rc = live_rebuild_one_file(k, drive_idx, vpaths[i],
                                       shown ? shown : "(a file)", overwrite);
        free(shown);
        if (rc == 0)
            rebuilt++;
        else if (rc == 2) {
            stopped = 1;
            break;
        } else if (rc > 0)
            skipped++;
        else
            failed++;
    }

    free_paths(vpaths, total);

    if (stopped) {
        /* No "done" line: the client must not take a partial run for a
         * complete one.  (A client that went away hears nothing.) */
        ctrl_release(c);
        ctrl_send(k, "error rebuild stopped after %u of %u files: "
                     "the filesystem is unmounting\n",
                  rebuilt + failed + skipped, total);
        return;
    }

    /* The drive is back (if it was treated as missing), and so may be
     * data: parity that could not be updated without it is tried again now
     * rather than at the next periodic retry. */
    drive_recheck_absent(s);
    if (s->journal)
        journal_retry_stale(s->journal);

    ctrl_release(c);
    ctrl_send(k, "done %u %u skipped=%u\n", rebuilt, failed, skipped);
}

/*--------------------------------------------------------------------
 * Run a scrub or repair pass and stream the result to conn.
 * repair=0: verify only; repair=1: verify and fix mismatched parity.
 *------------------------------------------------------------------*/
/* "1,3" for a level mask (levels numbered from 1), "-" for none. */
static const char *mask_list(uint32_t mask, char *buf, size_t sz)
{
    size_t n = 0;
    buf[0] = '\0';
    for (unsigned p = 0; p < LR_LEV_MAX; p++) {
        if (!(mask & (1u << p)))
            continue;
        int w = snprintf(buf + n, sz - n, "%s%u", n ? "," : "", p + 1);
        if (w < 0 || (size_t)w >= sz - n)
            break;
        n += (size_t)w;
    }
    if (n == 0)
        snprintf(buf, sz, "-");
    return buf;
}

/*
 * status: one line of KEY=VALUE pairs saying how protected the array is.
 *   levels      parity levels configured
 *   valid       levels in use (recovery decodes with them)
 *   parked      levels taken out of use until the next mount (writes failed)
 *   resync      levels being written in full, and how far: L:POS/END
 *   dirty       positions waiting for their parity to be recomputed
 *   stale       positions whose parity could not be recomputed (data
 *               unreadable, or a parity write failed); retry_in seconds
 *               until they are tried again
 *   absent      drives treated as missing (hung ones included)
 *   hung        drives that did not answer within drive_timeout
 *   busy        the long command a connection is running: rebuild:NAME,
 *               scrub, repair, import, or -
 *   scrub       1 while a scrub or repair runs (from a signal too)
 *   parity_full a parity volume ran out of space: files cannot grow
 */
static void live_do_status(lr_ctrl_conn *k)
{
    lr_state *s = k->ctrl->state;
    lr_journal_status js;
    memset(&js, 0, sizeof(js));
    if (s->journal)
        journal_status(s->journal, &js);

    uint32_t open_mask = s->parity ? parity_open_mask(s->parity) : 0;
    uint32_t valid     = __atomic_load_n(&s->parity_valid, __ATOMIC_RELAXED);
    char vbuf[32], pbuf[32], rbuf[80], absent[1024];

    mask_list(valid & open_mask, vbuf, sizeof(vbuf));
    mask_list(js.parked, pbuf, sizeof(pbuf));
    if (js.resync_levels) {
        char lbuf[32];
        snprintf(rbuf, sizeof(rbuf), "%s:%u/%u",
                 mask_list(js.resync_levels, lbuf, sizeof(lbuf)),
                 js.resync_pos, js.resync_end);
    } else {
        snprintf(rbuf, sizeof(rbuf), "-");
    }

    size_t n = 0;
    absent[0] = '\0';
    for (unsigned d = 0; d < s->drive_count; d++) {
        if (!state_drive_absent(s, d))
            continue;
        int w = snprintf(absent + n, sizeof(absent) - n, "%s%s",
                         n ? "," : "", s->drives[d].name);
        if (w < 0 || (size_t)w >= sizeof(absent) - n)
            break;
        n += (size_t)w;
    }
    if (n == 0)
        snprintf(absent, sizeof(absent), "-");

    char hung[1024];
    n = 0;
    hung[0] = '\0';
    for (unsigned d = 0; d < s->drive_count; d++) {
        if (!__atomic_load_n(&s->drives[d].hung, __ATOMIC_ACQUIRE))
            continue;
        int w = snprintf(hung + n, sizeof(hung) - n, "%s%s",
                         n ? "," : "", s->drives[d].name);
        if (w < 0 || (size_t)w >= sizeof(hung) - n)
            break;
        n += (size_t)w;
    }
    if (n == 0)
        snprintf(hung, sizeof(hung), "-");

    char busy[sizeof(k->ctrl->busy_tag)];
    pthread_mutex_lock(&k->ctrl->conn_lock);
    snprintf(busy, sizeof(busy), "%s",
             k->ctrl->busy_tag[0] ? k->ctrl->busy_tag : "-");
    pthread_mutex_unlock(&k->ctrl->conn_lock);

    char spos[32] = "-";
    uint32_t end = __atomic_load_n(&s->scrub_end, __ATOMIC_RELAXED);
    if (end > 0)
        snprintf(spos, sizeof(spos), "%u/%u",
                 __atomic_load_n(&s->scrub_pos, __ATOMIC_RELAXED), end);

    ctrl_send(k,
              "status levels=%u valid=%s parked=%s resync=%s dirty=%u "
              "stale=%u retry_in=%u absent=%s hung=%s busy=%s scrub=%d "
              "scrub_pos=%s parity_full=%d checksums=%s\n",
              s->parity ? s->parity->levels : 0, vbuf, pbuf, rbuf,
              js.dirty, js.stale, js.retry_in, absent, hung, busy, js.scrub,
              spos,
              s->parity ? __atomic_load_n(&s->parity->nospace,
                                          __ATOMIC_RELAXED) : 0,
              sums_state_word(s));
}

/* Ask the scrub or repair that is running, whoever started it, to stop. */
static void live_do_scrub_stop(lr_ctrl_conn *k)
{
    lr_state *s = k->ctrl->state;
    if (__atomic_load_n(&s->scrub_end, __ATOMIC_RELAXED) == 0) {
        ctrl_send(k, "error no scrub is running\n");
        return;
    }
    __atomic_store_n(&s->scrub_cancel, 1, __ATOMIC_RELEASE);
    ctrl_send(k, "ok stopping\n");
}

static void live_do_scrub(lr_ctrl_conn *k, int repair)
{
    lr_ctrl  *c = k->ctrl;
    lr_state *s = c->state;

    if (!s->parity || s->parity->levels == 0) {
        ctrl_send(k, "error no parity configured\n");
        return;
    }
    if (ctrl_claim(k, repair ? "a repair" : "a scrub",
                   repair ? "repair" : "scrub") != 0)
        return;

    /* One at a time, with one started by signal too: two passes would
     * repair over each other. */
    if (s->journal && journal_scrub_begin(s->journal) != 0) {
        ctrl_release(c);
        ctrl_send(k, "error a scrub is already running\n");
        return;
    }

    lr_scrub_result result;
    int rc = parity_scrub(s, &result, repair, &c->stop);

    if (s->journal)
        journal_scrub_end(s->journal);
    ctrl_release(c);

    if (rc < 0) {
        ctrl_send(k, "error out of memory\n");
        return;
    }
    if (rc > 0) {
        ctrl_send(k, "error scrub stopped after %u positions: %s\n",
                  result.positions_checked,
                  __atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)
                      ? "the filesystem is unmounting" : "asked to stop");
        return;
    }

    if (repair)
        ctrl_send(k, "done %u %u fixed=%u errors=%u\n",
                  result.positions_checked,
                  result.parity_mismatches,
                  result.parity_fixed,
                  result.read_errors);
    else
        ctrl_send(k, "done %u %u errors=%u\n",
                  result.positions_checked,
                  result.parity_mismatches,
                  result.read_errors);
}

/*--------------------------------------------------------------------
 * Adopt files on the drives that the content file does not know, under
 * the directory `subtree` ("" or "/" for everything).
 *------------------------------------------------------------------*/
static void live_do_import(lr_ctrl_conn *k, const char *subtree)
{
    lr_ctrl  *c = k->ctrl;
    lr_state *s = c->state;
    char dir[PATH_MAX];
    if (!subtree[0])
        subtree = "/";
    if (subtree[0] != '/' || strstr(subtree, "/../") || strstr(subtree, "/./") ||
        (strlen(subtree) >= 3 && strcmp(subtree + strlen(subtree) - 3, "/..") == 0)) {
        ctrl_send(k, "error the directory must be an absolute path in "
                           "the array\n");
        return;
    }
    snprintf(dir, sizeof(dir), "%s", subtree);
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/')
        dir[--n] = '\0';

    if (ctrl_claim(k, "an import", "import") != 0)
        return;
    uint64_t all[4] = { ~0ull, ~0ull, ~0ull, ~0ull };
    lr_import_result r;
    int rc = import_untracked(s, all, dir, 1, &r);
    ctrl_release(c);
    if (rc != 0) {
        ctrl_send(k, "error out of memory after adopting %u file(s)\n",
                  r.files);
        return;
    }
    ctrl_send(k, "done %u %u skipped=%u\n", r.files, r.symlinks,
              r.skipped);
}

/*--------------------------------------------------------------------
 * Handle one connection: read command line, dispatch.
 *------------------------------------------------------------------*/
static void handle_connection(lr_ctrl_conn *k)
{
    char line[PATH_MAX + 128];
    int  len = 0;

    /* Only a few connections are served at a time, so a client that
     * connects and then says nothing, or stops reading its replies, must
     * not be able to hold one: give it a few seconds for either. */
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(k->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    tv.tv_sec = 30;
    setsockopt(k->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    /* Read one line (up to newline or buffer full).  A connection that
     * ends, times out or is stopped (unmount) before sending anything gets
     * no reply. */
    int got_any = 0;
    while (len < (int)sizeof(line) - 1) {
        ssize_t n = read(k->fd, line + len, 1);
        if (n <= 0) {
            if (!got_any)
                return;
            break;
        }
        got_any = 1;
        if (line[len] == '\n') {
            line[len] = '\0';
            break;
        }
        len++;
    }
    line[len] = '\0';

    /* Strip trailing CR */
    while (len > 0 && line[len - 1] == '\r')
        line[--len] = '\0';

    if (strncmp(line, "rebuild ", 8) == 0)
        live_do_rebuild(k, line + 8, 0);
    else if (strncmp(line, "rebuild-overwrite ", 18) == 0)
        live_do_rebuild(k, line + 18, 1);
    else if (strcmp(line, "scrub repair") == 0)
        live_do_scrub(k, 1);
    else if (strcmp(line, "scrub") == 0)
        live_do_scrub(k, 0);
    else if (strcmp(line, "status") == 0)
        live_do_status(k);
    else if (strcmp(line, "scrub-stop") == 0)
        live_do_scrub_stop(k);
    else if (strcmp(line, "import") == 0)
        live_do_import(k, "/");
    else if (strncmp(line, "import ", 7) == 0)
        live_do_import(k, line + 7);
    else
        ctrl_send(k, "error unknown command\n");
}

/* Thread serving one connection. */
static void *conn_thread(void *arg)
{
    lr_ctrl_conn *k = (lr_ctrl_conn *)arg;
    lr_ctrl      *c = k->ctrl;

    if (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE))
        handle_connection(k);

    pthread_mutex_lock(&c->conn_lock);
    int fd = k->fd;
    k->fd       = -1;
    k->finished = 1;
    pthread_mutex_unlock(&c->conn_lock);
    close(fd);
    return NULL;
}

/* Answer a connection that will not be served, without waiting on it. */
static void refuse(int conn, const char *msg)
{
    ssize_t w = send(conn, msg, strlen(msg), MSG_NOSIGNAL | MSG_DONTWAIT);
    (void)w;
    close(conn);
}

/*--------------------------------------------------------------------
 * Accept thread
 *------------------------------------------------------------------*/
static void *ctrl_thread(void *arg)
{
    lr_ctrl *c = (lr_ctrl *)arg;

    while (__atomic_load_n(&c->running, __ATOMIC_ACQUIRE)) {
        int conn = accept4(c->sock_fd, NULL, NULL, SOCK_CLOEXEC);
        if (conn < 0) {
            if (errno == EINVAL || errno == EBADF || errno == ENOTSOCK)
                break;  /* socket was closed by ctrl_stop */
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            /* Out of descriptors or memory, for now: the socket must stay
             * served once that passes. */
            struct timespec pause = { 0, 200 * 1000 * 1000 };
            nanosleep(&pause, NULL);
            continue;
        }

        /* A free slot; threads that have finished are joined first.  A
         * finished thread no longer needs the lock, so joining under it
         * cannot wait for long. */
        pthread_mutex_lock(&c->conn_lock);
        lr_ctrl_conn *k = NULL;
        for (unsigned i = 0; i < LR_CTRL_CONNS; i++) {
            lr_ctrl_conn *x = &c->conns[i];
            if (x->joinable && x->finished) {
                pthread_join(x->thread, NULL);
                x->joinable = 0;
            }
            if (!x->joinable && !k)
                k = x;
        }
        if (!k || __atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&c->conn_lock);
            refuse(conn, "error busy: too many connections\n");
            continue;
        }
        k->fd       = conn;
        k->dead     = 0;
        k->finished = 0;
        if (lr_thread_create(&k->thread, conn_thread, k) != 0) {
            k->fd = -1;
            pthread_mutex_unlock(&c->conn_lock);
            refuse(conn, "error out of resources\n");
            continue;
        }
        k->joinable = 1;
        pthread_mutex_unlock(&c->conn_lock);
    }
    return NULL;
}

/*--------------------------------------------------------------------
 * Public API
 *------------------------------------------------------------------*/

int ctrl_open(lr_ctrl *c, struct lr_state *s)
{
    c->state   = s;
    c->running = 1;
    c->started = 0;
    c->stop    = 0;
    c->sock_fd = -1;
    c->busy[0] = '\0';
    for (unsigned i = 0; i < LR_CTRL_CONNS; i++) {
        c->conns[i].ctrl     = c;
        c->conns[i].fd       = -1;
        c->conns[i].dead     = 0;
        c->conns[i].joinable = 0;
        c->conns[i].finished = 0;
    }
    pthread_mutex_init(&c->conn_lock, NULL);

    if (s->cfg.content_count == 0)
        return -1;

    snprintf(c->sock_path, sizeof(c->sock_path), "%s.ctrl",
             s->cfg.content_paths[0]);

    /* Verify socket path fits in sockaddr_un.sun_path */
    struct sockaddr_un sa;
    if (strlen(c->sock_path) >= sizeof(sa.sun_path))
        return -1;

    c->sock_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (c->sock_fd < 0)
        return -1;

    /* Remove a stale socket.  The caller holds the array's instance lock,
     * so no other daemon can be listening on it. */
    unlink(c->sock_path);

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, c->sock_path, strlen(c->sock_path) + 1);

    /* Whoever can connect can start a scrub, a repair or a rebuild: the
     * owner only.  Nothing is accepted before listen(), so setting the mode
     * after bind() leaves no window. */
    if (bind(c->sock_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        chmod(c->sock_path, 0600) != 0 ||
        listen(c->sock_fd, 4) != 0) {
        close(c->sock_fd);
        c->sock_fd = -1;
        return -1;
    }

    return 0;
}

int ctrl_start(lr_ctrl *c)
{
    if (c->sock_fd < 0)
        return -1;
    if (c->started)
        return 0;
    if (lr_thread_create(&c->thread, ctrl_thread, c) != 0)
        return -1;
    c->started = 1;
    return 0;
}

void ctrl_stop(lr_ctrl *c)
{
    if (c->sock_fd < 0)
        return;

    __atomic_store_n(&c->running, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&c->stop, 1, __ATOMIC_RELEASE);

    /* accept() returns once the socket is shut down; the descriptor is
     * closed only after the thread is gone, so it cannot meet a reused one. */
    shutdown(c->sock_fd, SHUT_RDWR);
    if (c->started) {
        pthread_join(c->thread, NULL);
        c->started = 0;
    }
    close(c->sock_fd);
    c->sock_fd = -1;

    /* Stop reading from the clients being served: a read waiting for a
     * command returns.  The commands see c->stop and give up; their last
     * reply (why they stopped) still goes out, sent without waiting
     * (ctrl_send).  A thread that has not finished in 2 s (stuck in a send
     * to a client that does not read) is cut off altogether. */
    pthread_mutex_lock(&c->conn_lock);
    for (unsigned i = 0; i < LR_CTRL_CONNS; i++)
        if (c->conns[i].fd >= 0)
            shutdown(c->conns[i].fd, SHUT_RD);
    pthread_mutex_unlock(&c->conn_lock);

    for (int wait = 0; wait < 200; wait++) {
        int busy = 0;
        pthread_mutex_lock(&c->conn_lock);
        for (unsigned i = 0; i < LR_CTRL_CONNS; i++)
            busy |= c->conns[i].joinable && !c->conns[i].finished;
        pthread_mutex_unlock(&c->conn_lock);
        if (!busy)
            break;
        struct timespec ts = { 0, 10 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    pthread_mutex_lock(&c->conn_lock);
    for (unsigned i = 0; i < LR_CTRL_CONNS; i++)
        if (c->conns[i].fd >= 0)
            shutdown(c->conns[i].fd, SHUT_RDWR);
    pthread_mutex_unlock(&c->conn_lock);

    for (unsigned i = 0; i < LR_CTRL_CONNS; i++) {
        if (c->conns[i].joinable) {
            pthread_join(c->conns[i].thread, NULL);
            c->conns[i].joinable = 0;
        }
    }
    unlink(c->sock_path);
}
