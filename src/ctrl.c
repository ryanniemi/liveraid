#define _GNU_SOURCE   /* accept4 */
#include "ctrl.h"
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
static int ctrl_send(lr_ctrl *c, int conn, const char *fmt, ...)
{
    char buf[4096];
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
    if (c->conn_dead)
        return -1;

    for (int done = 0; done < n; ) {
        ssize_t w = send(conn, buf + done, (size_t)(n - done), MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            c->conn_dead = 1;
            return -1;
        }
        done += (int)w;
    }
    return 0;
}

/* Should the command in progress give up? */
static int ctrl_cancelled(const lr_ctrl *c)
{
    return c->stop || c->conn_dead;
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
static int live_rebuild_one_file(lr_ctrl *c, int conn,
                                  unsigned drive_idx, const char *vpath,
                                  int overwrite)
{
    lr_state *s = c->state;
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
        ctrl_send(c, conn, "skip %s busy\n", vpath);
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
        ctrl_send(c, conn, "skip %s present\n", vpath);
        return 1;
    }

    /* --- Create parent dirs --- */
    if (drive_mkdirs(s, drive_idx, real_path) != 0) {
        ctrl_send(c, conn, "fail %s cannot create its directory: %s\n",
                  vpath, strerror(errno));
        return -1;
    }

    /* --- Open the output file ---
     * The file is built under a temporary name and renamed into place once
     * complete: a file that is still there is not destroyed by a rebuild
     * that fails, and nothing ever sees a partly written file. */
    char tmp_path[PATH_MAX + 32];
    int fd = drive_open_temp(real_path, tmp_path, sizeof(tmp_path));
    if (fd < 0) {
        ctrl_send(c, conn, "fail %s cannot create: %s\n", vpath, strerror(errno));
        return -1;
    }
    fchmod(fd, ((mode & 07777) ? (mode & 07777) : 0644) | 0600);

    void *block_buf = malloc(bs);
    if (!block_buf) {
        close(fd);
        unlink(tmp_path);
        ctrl_send(c, conn, "fail %s out of memory\n", vpath);
        return -1;
    }

    /* --- Recover blocks --- */
    int ok = 1;
    int gave_up = 0;
    for (uint32_t blk = 0; blk < block_count; blk++) {
        uint32_t pos = pos_start + blk;

        if (ctrl_cancelled(c)) {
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
            ctrl_send(c, conn, rc == LR_RECOVER_STALE
                                ? "fail %s parity not current at block %u\n"
                                : "fail %s parity error at block %u\n",
                      vpath, blk);
            ok = 0;
            break;
        }

        size_t write_len = bs;
        if (blk == block_count - 1 && file_size > 0) {
            size_t tail = (size_t)(file_size % bs);
            if (tail != 0)
                write_len = tail;
        }

        ssize_t n = pwrite(fd, block_buf, write_len, (off_t)blk * bs);
        if (n != (ssize_t)write_len) {
            ctrl_send(c, conn, "fail %s write error at block %u: %s\n",
                      vpath, blk, strerror(errno));
            ok = 0;
            break;
        }
    }

    free(block_buf);

    /* The data must be on disk before the file takes the place of whatever
     * is there now. */
    if (ok && fsync(fd) != 0) {
        ctrl_send(c, conn, "fail %s fsync: %s\n", vpath, strerror(errno));
        ok = 0;
    }
    if (close(fd) != 0 && ok) {
        ctrl_send(c, conn, "fail %s close: %s\n", vpath, strerror(errno));
        ok = 0;
    }

    if (!ok) {
        unlink(tmp_path);
        return gave_up ? 2 : -1;
    }

    /* --- Restore metadata ---
     * Owner first (best effort, it needs root): a change of owner clears
     * setuid/setgid.  The mode is widened so liveraid can always read and
     * write the file; the recorded mode is what the mount reports. */
    int chown_rc = lchown(tmp_path, uid, gid);
    (void)chown_rc;
    if (mode & 07777)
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
    lr_file *now = state_find_file(s, vpath);
    int same = now == f && now->drive_idx == drive_idx &&
               now->open_count == 0 && now->change_seq == change_seq &&
               now->parity_pos_start == pos_start &&
               now->block_count == block_count && now->size == file_size;
    int rename_errno = 0;
    if (same && rename(tmp_path, real_path) != 0)
        rename_errno = errno;
    pthread_rwlock_unlock(&s->state_lock);

    if (!same) {
        unlink(tmp_path);
        ctrl_send(c, conn, "skip %s busy\n", vpath);
        return 1;
    }
    if (rename_errno) {
        ctrl_send(c, conn, "fail %s cannot rename into place: %s\n",
                  vpath, strerror(rename_errno));
        unlink(tmp_path);
        return -1;
    }

    ctrl_send(c, conn, "ok %s\n", vpath);
    return 0;
}

/*--------------------------------------------------------------------
 * Rebuild all files on drive_name; stream progress to conn.
 *------------------------------------------------------------------*/
static void live_do_rebuild(lr_ctrl *c, int conn, const char *args,
                            int overwrite)
{
    lr_state *s = c->state;

    /* "DRIVE" or "DRIVE init" (drive names hold no spaces) */
    char drive_name[64] = "", extra[16] = "";
    int  nargs = sscanf(args, "%63s %15s", drive_name, extra);
    int  force_init = nargs == 2 && strcmp(extra, "init") == 0;
    if (nargs < 1 || (nargs == 2 && !force_init)) {
        ctrl_send(c, conn, "error usage: rebuild DRIVE [init]\n");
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
        ctrl_send(c, conn, "error drive '%s' not found\n", drive_name);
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

    char (*vpaths)[PATH_MAX] = NULL;
    if (total > 0) {
        vpaths = malloc((size_t)total * PATH_MAX);
        if (!vpaths) {
            pthread_rwlock_unlock(&s->state_lock);
            ctrl_send(c, conn, "error out of memory\n");
            return;
        }
        unsigned idx = 0;
        node = lr_list_head(&s->file_list);
        while (node && idx < total) {
            lr_file *f = (lr_file *)node->data;
            if (f->drive_idx == drive_idx)
                snprintf(vpaths[idx++], PATH_MAX, "%s", f->vpath);
            node = node->next;
        }
        total = idx;
    }
    pthread_rwlock_unlock(&s->state_lock);

    /* Is the disk at the drive's directory this drive's (or a new one)? */
    char why[256];
    if (drive_prepare_rebuild(s, drive_idx, force_init, why) != 0) {
        free(vpaths);
        ctrl_send(c, conn, "error refusing to write to drive '%s': %s\n",
                  drive_name, why);
        return;
    }

    /* Bring parity up to date before decoding with it.  Positions that
     * cannot be updated stay stale and are refused by the recovery. */
    if (s->journal)
        journal_flush(s->journal);

    /* Directories whose only copy was on this drive. */
    drive_restore_dirs(s, drive_idx);

    ctrl_send(c, conn, "progress 0 %u (starting)\n", total);

    unsigned rebuilt = 0, failed = 0, skipped = 0;
    int stopped = 0;
    for (unsigned i = 0; i < total; i++) {
        if (ctrl_cancelled(c)) {
            stopped = 1;
            break;
        }
        ctrl_send(c, conn, "progress %u %u %s\n", i + 1, total, vpaths[i]);
        int rc = live_rebuild_one_file(c, conn, drive_idx, vpaths[i],
                                       overwrite);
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

    free(vpaths);

    if (stopped) {
        /* No "done" line: the client must not take a partial run for a
         * complete one. */
        ctrl_send(c, conn, "error rebuild stopped after %u of %u files: "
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

    ctrl_send(c, conn, "done %u %u skipped=%u\n", rebuilt, failed, skipped);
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
 *   absent      drives treated as missing
 *   parity_full a parity volume ran out of space: files cannot grow
 */
static void live_do_status(lr_ctrl *c, int conn)
{
    lr_state *s = c->state;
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

    ctrl_send(c, conn,
              "status levels=%u valid=%s parked=%s resync=%s dirty=%u "
              "stale=%u retry_in=%u absent=%s parity_full=%d\n",
              s->parity ? s->parity->levels : 0, vbuf, pbuf, rbuf,
              js.dirty, js.stale, js.retry_in, absent,
              s->parity ? __atomic_load_n(&s->parity->nospace,
                                          __ATOMIC_RELAXED) : 0);
}

static void live_do_scrub(lr_ctrl *c, int conn, int repair)
{
    lr_state *s = c->state;

    if (!s->parity || s->parity->levels == 0) {
        ctrl_send(c, conn, "error no parity configured\n");
        return;
    }

    /* One at a time: two passes would repair over each other. */
    if (s->journal && journal_scrub_begin(s->journal) != 0) {
        ctrl_send(c, conn, "error a scrub is already running\n");
        return;
    }

    lr_scrub_result result;
    int rc = parity_scrub(s, &result, repair, &c->stop);

    if (s->journal)
        journal_scrub_end(s->journal);

    if (rc < 0) {
        ctrl_send(c, conn, "error out of memory\n");
        return;
    }
    if (rc > 0) {
        ctrl_send(c, conn, "error scrub stopped after %u positions: the "
                           "filesystem is unmounting\n",
                  result.positions_checked);
        return;
    }

    if (repair)
        ctrl_send(c, conn, "done %u %u fixed=%u errors=%u\n",
                  result.positions_checked,
                  result.parity_mismatches,
                  result.parity_fixed,
                  result.read_errors);
    else
        ctrl_send(c, conn, "done %u %u errors=%u\n",
                  result.positions_checked,
                  result.parity_mismatches,
                  result.read_errors);
}

/*--------------------------------------------------------------------
 * Adopt files on the drives that the content file does not know, under
 * the directory `subtree` ("" or "/" for everything).
 *------------------------------------------------------------------*/
static void live_do_import(lr_ctrl *c, int conn, const char *subtree)
{
    lr_state *s = c->state;
    char dir[PATH_MAX];
    if (!subtree[0])
        subtree = "/";
    if (subtree[0] != '/' || strstr(subtree, "/../") || strstr(subtree, "/./") ||
        (strlen(subtree) >= 3 && strcmp(subtree + strlen(subtree) - 3, "/..") == 0)) {
        ctrl_send(c, conn, "error the directory must be an absolute path in "
                           "the array\n");
        return;
    }
    snprintf(dir, sizeof(dir), "%s", subtree);
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/')
        dir[--n] = '\0';

    uint64_t all[4] = { ~0ull, ~0ull, ~0ull, ~0ull };
    lr_import_result r;
    if (import_untracked(s, all, dir, 1, &r) != 0) {
        ctrl_send(c, conn, "error out of memory after adopting %u file(s)\n",
                  r.files);
        return;
    }
    ctrl_send(c, conn, "done %u %u skipped=%u\n", r.files, r.symlinks,
              r.skipped);
}

/*--------------------------------------------------------------------
 * Handle one connection: read command line, dispatch.
 *------------------------------------------------------------------*/
static void handle_connection(lr_ctrl *c, int conn)
{
    char line[512];
    int  len = 0;

    /* One connection is served at a time, so a client that connects and
     * then says nothing, or stops reading its replies, must not be able to
     * hold the server: give it a few seconds for either. */
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    tv.tv_sec = 30;
    setsockopt(conn, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    /* Read one line (up to newline or buffer full) */
    while (len < (int)sizeof(line) - 1) {
        ssize_t n = read(conn, line + len, 1);
        if (n <= 0)
            break;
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
        live_do_rebuild(c, conn, line + 8, 0);
    else if (strncmp(line, "rebuild-overwrite ", 18) == 0)
        live_do_rebuild(c, conn, line + 18, 1);
    else if (strcmp(line, "scrub repair") == 0)
        live_do_scrub(c, conn, 1);
    else if (strcmp(line, "scrub") == 0)
        live_do_scrub(c, conn, 0);
    else if (strcmp(line, "status") == 0)
        live_do_status(c, conn);
    else if (strcmp(line, "import") == 0)
        live_do_import(c, conn, "/");
    else if (strncmp(line, "import ", 7) == 0)
        live_do_import(c, conn, line + 7);
    else
        ctrl_send(c, conn, "error unknown command\n");
}

/*--------------------------------------------------------------------
 * Accept thread
 *------------------------------------------------------------------*/
static void *ctrl_thread(void *arg)
{
    lr_ctrl *c = (lr_ctrl *)arg;

    while (c->running) {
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
        pthread_mutex_lock(&c->conn_lock);
        c->conn_fd   = conn;
        c->conn_dead = 0;
        pthread_mutex_unlock(&c->conn_lock);

        if (!c->stop)
            handle_connection(c, conn);

        pthread_mutex_lock(&c->conn_lock);
        c->conn_fd = -1;
        pthread_mutex_unlock(&c->conn_lock);
        close(conn);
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
    c->conn_fd = -1;
    c->conn_dead = 0;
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

    c->running = 0;
    c->stop    = 1;
    shutdown(c->sock_fd, SHUT_RDWR);
    close(c->sock_fd);
    c->sock_fd = -1;

    /* Cut off the client being served: a read waiting for its command
     * returns, and replies stop blocking.  The command itself sees c->stop. */
    pthread_mutex_lock(&c->conn_lock);
    if (c->conn_fd >= 0)
        shutdown(c->conn_fd, SHUT_RDWR);
    pthread_mutex_unlock(&c->conn_lock);

    if (c->started) {
        pthread_join(c->thread, NULL);
        c->started = 0;
    }
    unlink(c->sock_path);
}
