#include "sums.h"
#include "rebuild.h"
#include "config.h"
#include "state.h"
#include "metadata.h"
#include "parity.h"
#include "journal.h"
#include "lock.h"
#include "lr_list.h"
#include "drive.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <getopt.h>
#include <signal.h>
#include <limits.h>

/*--------------------------------------------------------------------
 * Reconstruct one file from parity onto its drive path.
 * Returns 0 on success, -1 on failure.
 *------------------------------------------------------------------*/
static int rebuild_one_file(lr_state *s, unsigned drive_idx, lr_file *f,
                             void *block_buf)
{
    uint32_t bs = s->cfg.block_size;

    /* Ensure parent directories exist */
    if (drive_mkdirs(s, drive_idx, f->real_path) != 0) {
        fprintf(stderr, "rebuild:   cannot create the directories of '%s': "
                        "%s\n", f->real_path, strerror(errno));
        return -1;
    }

    /* Build the file under a temporary name and rename it into place once
     * complete, so a failed rebuild never replaces a file that is there. */
    char tmp_path[PATH_MAX + 32];
    int fd = drive_open_temp(f->real_path, tmp_path, sizeof(tmp_path));
    if (fd < 0) {
        fprintf(stderr, "rebuild:   cannot create a temporary file for '%s': "
                        "%s\n", f->real_path, strerror(errno));
        return -1;
    }
    fchmod(fd, (f->mode ? (f->mode & 07777) : 0644) | 0600);

    int ok = 1;
    for (uint32_t blk = 0; blk < f->block_count; blk++) {
        uint32_t pos = f->parity_pos_start + blk;

        /* Nothing else is running (the instance lock is held), but the
         * call still wants its locks. */
        pthread_rwlock_wrlock(&s->write_lock);
        pthread_rwlock_rdlock(&s->state_lock);
        int rc = parity_recover_block(s, drive_idx, pos, block_buf);
        pthread_rwlock_unlock(&s->state_lock);
        pthread_rwlock_unlock(&s->write_lock);

        if (rc != 0) {
            if (rc == LR_RECOVER_BAD)
                fprintf(stderr, "rebuild:   block %u (pos %u) does not match "
                                "its checksum: a block it was rebuilt from "
                                "has gone bad\n", blk, pos);
            else
                fprintf(stderr, rc == LR_RECOVER_STALE
                        ? "rebuild:   parity is not current at pos %u\n"
                        : "rebuild:   parity_recover_block failed at pos %u\n",
                        pos);
            ok = 0;
            break;
        }

        /* Last block: only write bytes within the actual file size */
        size_t write_len = bs;
        if (blk == f->block_count - 1 && f->size > 0) {
            size_t tail = (size_t)(f->size % bs);
            if (tail != 0)
                write_len = tail;
        }

        if (drive_block_is_zero(block_buf, write_len))
            continue;                   /* left a hole: sparse stays sparse */
        ssize_t n = pwrite(fd, block_buf, write_len, (off_t)blk * bs);
        if (n != (ssize_t)write_len) {
            fprintf(stderr, "rebuild:   pwrite failed at block %u: %s\n",
                    blk, strerror(errno));
            ok = 0;
            break;
        }
    }
    if (ok && ftruncate(fd, (off_t)f->size) != 0) {
        fprintf(stderr, "rebuild:   cannot set the size of '%s': %s\n",
                tmp_path, strerror(errno));
        ok = 0;
    }

    if (ok && fsync(fd) != 0) {
        fprintf(stderr, "rebuild:   fsync of '%s': %s\n",
                tmp_path, strerror(errno));
        ok = 0;
    }
    if (close(fd) != 0 && ok) {
        fprintf(stderr, "rebuild:   close of '%s': %s\n",
                tmp_path, strerror(errno));
        ok = 0;
    }

    if (!ok) {
        unlink(tmp_path); /* remove partial file */
        return -1;
    }

    /* Restore file metadata: owner first (best effort, it needs root),
     * since a change of owner clears setuid/setgid; then the mode, widened
     * so that liveraid can always read and write the file. */
    int chown_rc = lchown(tmp_path, f->uid, f->gid);
    (void)chown_rc;
    /* Only a mode of 0 is unknown: 000 permissions are what the owner set. */
    if (f->mode)
        chmod(tmp_path, (f->mode & 07777) | 0600);

    if (f->mtime_sec != 0) {
        struct timespec ts[2];
        ts[0].tv_sec  = f->mtime_sec;
        ts[0].tv_nsec = f->mtime_nsec;
        ts[1].tv_sec  = f->mtime_sec;
        ts[1].tv_nsec = f->mtime_nsec;
        utimensat(AT_FDCWD, tmp_path, ts, 0);
    }

    if (rename(tmp_path, f->real_path) != 0) {
        fprintf(stderr, "rebuild:   cannot rename '%s' into place: %s\n",
                tmp_path, strerror(errno));
        unlink(tmp_path);
        return -1;
    }

    return 0;
}

/*--------------------------------------------------------------------
 * Iterate all files on drive_idx and reconstruct each from parity.
 *------------------------------------------------------------------*/
static int do_rebuild(lr_state *s, unsigned drive_idx, int overwrite,
                      int force_init)
{
    uint32_t bs = s->cfg.block_size;

    /* Count files on this drive */
    unsigned total = 0;
    lr_list_node *node = lr_list_head(&s->file_list);
    while (node) {
        lr_file *f = (lr_file *)node->data;
        if (f->drive_idx == drive_idx)
            total++;
        node = node->next;
    }

    fprintf(stderr, "rebuild: drive '%s' (%s) — %u file(s) to reconstruct\n",
            s->drives[drive_idx].name, s->drives[drive_idx].dir, total);

    char why[256];
    if (drive_prepare_rebuild(s, drive_idx, force_init, why) != 0) {
        fprintf(stderr, "rebuild: refusing to write to drive '%s': %s\n",
                s->drives[drive_idx].name, why);
        return 1;
    }

    int dirs = drive_restore_dirs(s, drive_idx);
    if (dirs > 0)
        fprintf(stderr, "rebuild: %d director%s that had no copy on any other "
                        "drive made again\n", dirs, dirs == 1 ? "y" : "ies");

    if (total == 0) {
        fprintf(stderr, "rebuild: nothing to do\n");
        return 0;
    }

    void *block_buf = malloc(bs);
    if (!block_buf) {
        fprintf(stderr, "rebuild: out of memory\n");
        return 1;
    }

    unsigned rebuilt = 0, failed = 0, skipped = 0;
    node = lr_list_head(&s->file_list);
    while (node) {
        lr_file *f = (lr_file *)node->data;
        node = node->next;

        if (f->drive_idx != drive_idx)
            continue;

        /* A file that is there is left alone unless asked otherwise: it may
         * well be newer than its record (the record is as old as the last
         * save), and the reconstruction would then replace good data with
         * an older or shorter version. */
        struct stat st;
        if (!overwrite && lstat(f->real_path, &st) == 0) {
            skipped++;
            fprintf(stderr, "rebuild: [%u/%u] SKIP %s (present)\n",
                    rebuilt + failed + skipped, total, f->vpath);
            continue;
        }

        if (rebuild_one_file(s, drive_idx, f, block_buf) == 0) {
            rebuilt++;
            fprintf(stderr, "rebuild: [%u/%u] OK   %s\n",
                    rebuilt + failed + skipped, total, f->vpath);
        } else {
            failed++;
            fprintf(stderr, "rebuild: [%u/%u] FAIL %s\n",
                    rebuilt + failed + skipped, total, f->vpath);
        }
    }

    free(block_buf);

    fprintf(stderr, "rebuild: complete — %u rebuilt, %u failed, %u skipped "
                    "(already present)\n", rebuilt, failed, skipped);
    if (skipped > 0)
        fprintf(stderr, "rebuild: to replace files that are present, run "
                        "again with -o\n");
    return (failed > 0) ? 1 : 0;
}

/*--------------------------------------------------------------------
 * Attempt rebuild via the running process's control socket.
 *
 * Returns:
 *   0  — no file failed (files skipped as present or busy count as done:
 *        they are reported, and a later run picks them up)
 *   1  — a file failed, the request was refused, or the connection was lost
 *  -2  — no live process listening (fall through to offline rebuild)
 *------------------------------------------------------------------*/
static int try_live_rebuild(const char *sock_path, const char *drive_name,
                            const char *drive_dir, int overwrite,
                            int force_init)
{
    struct sockaddr_un sa;
    if (strlen(sock_path) >= sizeof(sa.sun_path))
        return -2;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -2;

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, sock_path, strlen(sock_path) + 1);

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -2;
    }

    /* Send command.  The drive's directory goes along: the daemon writes to
     * the one it was mounted with, and refuses if this config differs. */
    char cmd[PATH_MAX + 128];
    int  n = snprintf(cmd, sizeof(cmd), "%s %s%s dir=%s\n",
                      overwrite ? "rebuild-overwrite" : "rebuild", drive_name,
                      force_init ? " init" : "", drive_dir);
    if (n >= (int)sizeof(cmd) ||
        send(fd, cmd, (size_t)n, MSG_NOSIGNAL) != n) {
        close(fd);
        return -2;
    }

    /* Read and print streaming response */
    int had_failures = 0, saw_done = 0, skipped_present = 0;
    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return -2;
    }

    /* Whole lines, however long: a piece of a long one must not be taken
     * for a line of its own. */
    char  *line = NULL;
    size_t line_cap = 0;
    while (getline(&line, &line_cap, fp) > 0) {
        fputs(line, stdout);
        fflush(stdout);
        if (strncmp(line, "done ", 5) == 0) {
            unsigned r = 0, f = 0;
            sscanf(line + 5, "%u %u", &r, &f);
            if (f > 0)
                had_failures = 1;
            saw_done = 1;
        } else if (strncmp(line, "error ", 6) == 0) {
            had_failures = 1;
            saw_done = 1;
        } else if (strncmp(line, "skip ", 5) == 0) {
            size_t l = strlen(line);
            if (l >= 9 && strcmp(line + l - 9, " present\n") == 0)
                skipped_present = 1;
        }
    }
    free(line);
    fclose(fp);  /* also closes fd */

    /* The reply ended without a verdict: the daemon went away mid-rebuild. */
    if (!saw_done) {
        fprintf(stderr, "rebuild: the connection to the running liveraid "
                        "process was lost before the rebuild finished\n");
        return 1;
    }
    if (skipped_present)
        fprintf(stderr, "rebuild: files that are present were left alone; "
                        "to replace them, run again with -o\n");

    return had_failures ? 1 : 0;
}

/*--------------------------------------------------------------------
 * Entry point: parse -c CONFIG -d DRIVE_NAME and run rebuild.
 *------------------------------------------------------------------*/
int cmd_rebuild(int argc, char *argv[])
{
    char *config_path = NULL;
    char *drive_name  = NULL;
    int   overwrite   = 0;
    int   force_init  = 0;
    int   opt;

    optind = 1; /* reset getopt state */
    while ((opt = getopt(argc, argv, "c:d:oi")) != -1) {
        switch (opt) {
        case 'c': config_path = optarg; break;
        case 'd': drive_name  = optarg; break;
        case 'o': overwrite   = 1;      break;
        case 'i': force_init  = 1;      break;
        default:
            fprintf(stderr,
                    "Usage: liveraid rebuild -c CONFIG -d DRIVE_NAME [-o] [-i]\n");
            return 1;
        }
    }

    if (!config_path || !drive_name) {
        fprintf(stderr,
                "rebuild: -c CONFIG and -d DRIVE_NAME are required\n"
                "Usage: liveraid rebuild -c CONFIG -d DRIVE_NAME [-o] [-i]\n"
                "  -o   also replace files that are present on the drive\n"
                "  -i   the drive's directory has no liveraid marker and is not\n"
                "       a mount point: write to it anyway\n");
        return 1;
    }

    /* The daemon may hang up on us; that is an error to report, not a
     * signal to die of. */
    signal(SIGPIPE, SIG_IGN);

    /* Load config */
    lr_config *cfg = calloc(1, sizeof(lr_config));
    if (!cfg) {
        fprintf(stderr, "rebuild: out of memory\n");
        return 1;
    }
    if (config_load(config_path, cfg) != 0) {
        fprintf(stderr, "rebuild: cannot load config '%s'\n", config_path);
        free(cfg);
        return 1;
    }

    const char *drive_dir = NULL;
    for (unsigned i = 0; i < cfg->drive_count; i++)
        if (strcmp(cfg->drives[i].name, drive_name) == 0)
            drive_dir = cfg->drives[i].dir;
    if (!drive_dir) {
        fprintf(stderr, "rebuild: drive '%s' not found in config\n",
                drive_name);
        free(cfg);
        return 1;
    }

    /* Try live rebuild if a running liveraid process is listening */
    if (cfg->content_count > 0) {
        char sock_path[PATH_MAX + 8];
        snprintf(sock_path, sizeof(sock_path), "%s.ctrl",
                 cfg->content_paths[0]);
        int lr = try_live_rebuild(sock_path, drive_name, drive_dir, overwrite,
                                  force_init);
        if (lr >= 0) {
            free(cfg);
            return lr;
        }
        /* lr == -2: nothing answered on the socket */
    }

    /* Offline rebuild, then, but only if there really is no daemon: one
     * whose control socket is not answering still owns the array, and one
     * that has just been unmounted is still saving.  The lock waits for the
     * second and refuses on the first. */
    int lock_fd = -1;
    if (cfg->content_count > 0) {
        long pid = 0;
        lock_fd = lr_lock_acquire(cfg->content_paths[0], &pid);
        if (lock_fd == LR_LOCK_BUSY)
            fprintf(stderr,
                    "rebuild: the array is in use by a liveraid process "
                    "(pid %ld) whose control socket did not answer.  Not "
                    "rebuilding underneath it: unmount it first.\n", pid);
        if (lock_fd < 0) {
            free(cfg);
            return 1;
        }
    }

    /* Initialise state */
    lr_state *s = calloc(1, sizeof(lr_state));
    if (!s) {
        fprintf(stderr, "rebuild: out of memory\n");
        free(cfg);
        lr_lock_release(lock_fd);
        return 1;
    }
    if (state_init(s, cfg) != 0) {
        fprintf(stderr, "rebuild: state_init failed\n");
        free(cfg);
        free(s);
        lr_lock_release(lock_fd);
        return 1;
    }
    free(cfg);

    /* Load metadata (file table) */
    if (metadata_load(s) != 0) {
        fprintf(stderr, "rebuild: metadata_load failed\n");
        state_done(s);
        free(s);
        lr_lock_release(lock_fd);
        return 1;
    }

    /* Find drive index */
    unsigned drive_idx = (unsigned)-1;
    for (unsigned i = 0; i < s->drive_count; i++) {
        if (strcmp(s->drives[i].name, drive_name) == 0) {
            drive_idx = i;
            break;
        }
    }
    if (drive_idx == (unsigned)-1) {
        fprintf(stderr, "rebuild: drive '%s' not found in config\n",
                drive_name);
        state_done(s);
        free(s);
        lr_lock_release(lock_fd);
        return 1;
    }

    /* Which drives are there?  A drive whose disk is not mounted is read
     * as missing, never through whatever lies underneath. */
    if (!s->array_id[0]) {
        fprintf(stderr, "rebuild: the content file has no array ID: has the "
                        "array ever been mounted?\n");
        state_done(s);
        free(s);
        lr_lock_release(lock_fd);
        return 1;
    }
    if (drive_check_all(s, NULL, 0) != 0) {
        state_done(s);
        free(s);
        lr_lock_release(lock_fd);
        return 1;
    }

    /* Open parity */
    lr_parity_handle *ph = calloc(1, sizeof(lr_parity_handle));
    if (!ph) {
        fprintf(stderr, "rebuild: out of memory\n");
        state_done(s);
        free(s);
        lr_lock_release(lock_fd);
        return 1;
    }
    /* Never create a parity file here: one that is missing is missing. */
    if (parity_open(ph, &s->cfg, s->array_id, s->cfg.parity_levels) != 0) {
        fprintf(stderr, "rebuild: cannot open parity files\n");
        free(ph);
        state_done(s);
        free(s);
        lr_lock_release(lock_fd);
        return 1;
    }
    s->parity = ph;
    s->parity_valid = parity_check_levels(s, 0);

    /* Load the dirty bitmap an earlier run left behind, if any: positions in
     * it have parity that is not current (the filesystem crashed, or was
     * unmounted while a drive was missing), and must not be decoded with.
     * The journal is never started, so the file is left as it is. */
    lr_journal *j = NULL;
    if (s->cfg.content_count > 0 && (j = calloc(1, sizeof(*j))) != NULL) {
        if (journal_init(j, s, 0, 1) == 0) {
            char        bm_paths[8][PATH_MAX + 8];
            const char *bm_ptrs[8];
            for (unsigned i = 0; i < s->cfg.content_count && i < 8; i++) {
                snprintf(bm_paths[i], sizeof(bm_paths[i]), "%s.bitmap",
                         s->cfg.content_paths[i]);
                bm_ptrs[i] = bm_paths[i];
            }
            if (journal_set_bitmap_paths(j, bm_ptrs,
                                         s->cfg.content_count) != 0) {
                fprintf(stderr,
                        "rebuild: the positions with out-of-date parity are "
                        "unknown, so no parity can be trusted\n");
                s->parity_valid = 0;
            }
            /* Positions the content file load found suspect have parity
             * that does not describe what the records say: never decode
             * with them. */
            for (unsigned i = 0; i < s->recover_dirty_count; i++)
                journal_mark_dirty_range(j, s->recover_dirty[i].drive,
                                         s->recover_dirty[i].start,
                                         s->recover_dirty[i].count);
            s->journal = j;
        } else {
            free(j);
            j = NULL;
        }
    }
    if (s->cfg.content_count > 0 && !j) {
        fprintf(stderr, "rebuild: out of memory\n");
        parity_close(ph);
        free(ph);
        state_done(s);
        free(s);
        lr_lock_release(lock_fd);
        return 1;
    }
    if (s->parity_valid == 0)
        fprintf(stderr, "rebuild: no parity level is usable; nothing can be "
                        "reconstructed\n");

    /* Rebuilt blocks are checked against their checksums, where there are
     * any (the files are only read). */
    if (sums_open(s, LR_SUMS_READ) != 0) {
        fprintf(stderr, "rebuild: out of memory\n");
        s->sums = NULL;
    }

    int rc = do_rebuild(s, drive_idx, overwrite, force_init);
    sums_close(s);

    if (j) {
        s->journal = NULL;
        journal_done(j);
        free(j);
    }
    parity_close(ph);
    free(ph);
    s->parity = NULL;
    state_done(s);
    free(s);
    lr_lock_release(lock_fd);
    return rc;
}
