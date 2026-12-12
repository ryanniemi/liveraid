#define _GNU_SOURCE   /* for open_memstream */
#include "intent.h"
#include "state.h"
#include "metadata.h"
#include "alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#define LOG_MAGIC "# liveraid log\n"

/* This boot of the machine, from the kernel ("" if it cannot be had).  The
 * log's header carries it: a log left by another boot means the machine
 * went down, and records it had not synced may be missing. */
static void boot_id(char out[48])
{
    out[0] = '\0';
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    ssize_t n = read(fd, out, 47);
    close(fd);
    if (n <= 0) {
        out[0] = '\0';
        return;
    }
    out[n] = '\0';
    out[strcspn(out, "\n")] = '\0';
}

/* The header: the magic line, the content generation the records follow,
 * and the boot. */
static int log_header(char *hdr, size_t sz, unsigned long long gen)
{
    char boot[48];
    boot_id(boot);
    return snprintf(hdr, sz, LOG_MAGIC "# generation: %llu\n# boot: %s\n",
                    gen, boot);
}

/* ------------------------------------------------------------------ */
/* Appending                                                           */
/* ------------------------------------------------------------------ */

static void log_failed(lr_intent *il, const char *what, int err)
{
    if (!il->failed)
        fprintf(stderr,
                "liveraid: ERROR: %s the intent log '%s' failed: %s.  "
                "Changes made from now until the next save of the content "
                "file would be lost in a crash.\n",
                what, il->path, strerror(err));
    il->failed = 1;
    il->fails++;
}

static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Begin a record: a memory stream to print it into. */
static FILE *rec_begin(lr_state *s, char **buf, size_t *len)
{
    if (!s->ilog)
        return NULL;
    *buf = NULL;
    *len = 0;
    FILE *m = open_memstream(buf, len);
    if (!m)
        log_failed(s->ilog, "building a record for", errno);
    return m;
}

/* Finish it: append "RECORD|CRC\n" to the log in one write. */
static void rec_end(lr_state *s, FILE *m, char **buf, size_t *len)
{
    lr_intent *il = s->ilog;

    if (fflush(m) != 0 || ferror(m)) {
        fclose(m);
        free(*buf);
        log_failed(il, "building a record for", ENOMEM);
        return;
    }
    uint32_t crc = metadata_crc32(*buf, *len);
    fprintf(m, "|%08X\n", crc);
    int bad = ferror(m);
    if (fclose(m) != 0 || bad) {
        free(*buf);
        log_failed(il, "building a record for", ENOMEM);
        return;
    }

    pthread_mutex_lock(&il->lock);
    if (write_all(il->fd, *buf, *len) != 0)
        log_failed(il, "writing to", errno);
    il->appended++;
    pthread_mutex_unlock(&il->lock);
    free(*buf);
}

void intent_log_file(lr_state *s, const lr_file *f)
{
    char *buf; size_t len;
    FILE *m = rec_begin(s, &buf, &len);
    if (!m)
        return;
    metadata_put_file(m, s, f);
    rec_end(s, m, &buf, &len);
}

void intent_log_dir(lr_state *s, const lr_dir *d)
{
    char *buf; size_t len;
    FILE *m = rec_begin(s, &buf, &len);
    if (!m)
        return;
    metadata_put_dir(m, d);
    rec_end(s, m, &buf, &len);
}

void intent_log_symlink(lr_state *s, const lr_symlink *sl)
{
    char *buf; size_t len;
    FILE *m = rec_begin(s, &buf, &len);
    if (!m)
        return;
    metadata_put_symlink(m, sl);
    rec_end(s, m, &buf, &len);
}

static void log_path_record(lr_state *s, const char *kind, const char *a,
                            const char *b)
{
    char *buf; size_t len;
    FILE *m = rec_begin(s, &buf, &len);
    if (!m)
        return;
    fputs(kind, m);
    fputc('|', m);
    metadata_put_escaped(m, a);
    if (b) {
        fputc('|', m);
        metadata_put_escaped(m, b);
    }
    rec_end(s, m, &buf, &len);
}

void intent_log_unlink(lr_state *s, const char *vpath)
{
    log_path_record(s, "unlink", vpath, NULL);
}

void intent_log_rmdir(lr_state *s, const char *vpath)
{
    log_path_record(s, "rmdir", vpath, NULL);
}

void intent_log_rename(lr_state *s, const char *from, const char *to)
{
    log_path_record(s, "rename", from, to);
}

void intent_log_gone(lr_state *s, const char *vpath, unsigned drive)
{
    log_path_record(s, "gone", s->drives[drive].name, vpath);
}

/* A short record of numbers, built on the stack: dirty records come with
 * writes, so they must be cheap.  Caller holds il->lock.  Returns 0 or -1. */
static int append_numbers(lr_intent *il, const char *kind, unsigned long long a,
                          unsigned long long b, int two)
{
    char rec[96];
    int  n = two ? snprintf(rec, sizeof(rec), "%s|%llu|%llu", kind, a, b)
                 : snprintf(rec, sizeof(rec), "%s|%llu", kind, a);
    uint32_t crc = metadata_crc32(rec, (size_t)n);
    n += snprintf(rec + n, sizeof(rec) - (size_t)n, "|%08X\n", crc);
    il->appended++;
    if (write_all(il->fd, rec, (size_t)n) != 0) {
        log_failed(il, "writing to", errno);
        return -1;
    }
    return 0;
}

void intent_log_dirty(lr_state *s, uint32_t start, uint32_t count,
                      unsigned drive)
{
    lr_intent *il = s->ilog;
    if (!il || count == 0)
        return;
    if (drive >= s->drive_count) {
        pthread_mutex_lock(&il->lock);
        append_numbers(il, "dirty", start, count, 1);
        pthread_mutex_unlock(&il->lock);
        return;
    }
    /* With the drive whose blocks changed (a name has no '|' or '\\'). */
    char rec[160];
    int  n = snprintf(rec, sizeof(rec), "dirty|%u|%u|%s", start, count,
                      s->drives[drive].name);
    uint32_t crc = metadata_crc32(rec, (size_t)n);
    n += snprintf(rec + n, sizeof(rec) - (size_t)n, "|%08X\n", crc);
    pthread_mutex_lock(&il->lock);
    il->appended++;
    if (write_all(il->fd, rec, (size_t)n) != 0)
        log_failed(il, "writing to", errno);
    pthread_mutex_unlock(&il->lock);
}

off_t intent_mark(lr_state *s)
{
    lr_intent *il = s->ilog;
    if (!il)
        return -1;
    off_t mark = -1;
    pthread_mutex_lock(&il->lock);
    if (append_numbers(il, "gen", (unsigned long long)s->generation, 0, 0) == 0) {
        mark = lseek(il->fd, 0, SEEK_END);
        il->mark_fails = il->fails;
    }
    pthread_mutex_unlock(&il->lock);
    return mark;
}

/* Copy [from, to) of src to the end of dst. */
static int copy_range(int src, int dst, off_t from, off_t to)
{
    char buf[65536];
    while (from < to) {
        size_t  want = (size_t)(to - from) < sizeof(buf) ? (size_t)(to - from)
                                                         : sizeof(buf);
        ssize_t n = pread(src, buf, want, from);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        if (write_all(dst, buf, (size_t)n) != 0)
            return -1;
        from += n;
    }
    return 0;
}

int intent_compact(lr_state *s, off_t mark, uint64_t gen)
{
    lr_intent *il = s->ilog;
    if (!il)
        return 0;
    /* The marker could not be written (the log is failing; it says so).
     * Nothing can tell the records before the snapshot from those after
     * it, so all are kept, and the log stays marked failed until a later
     * checkpoint gets a marker in. */
    if (mark < 0)
        return -1;

    char hdr[160];
    int  hn = log_header(hdr, sizeof(hdr), (unsigned long long)gen);
    char tmp[PATH_MAX + 16];
    snprintf(tmp, sizeof(tmp), "%s.tmp", il->path);

    /* What follows the marker, as far as it goes now.  Records are only
     * ever appended, and this is the only thing that replaces the file
     * (one checkpoint at a time), so it can be read without the lock. */
    pthread_mutex_lock(&il->lock);
    int   src  = il->fd;
    off_t end1 = lseek(src, 0, SEEK_END);
    pthread_mutex_unlock(&il->lock);

    int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0)
        goto fail;
    if (end1 < mark || write_all(fd, hdr, (size_t)hn) != 0 ||
        copy_range(src, fd, mark, end1) != 0 || fsync(fd) != 0)
        goto fail;

    /* Then, holding off appends, whatever came in meanwhile, and the
     * switch.  Normally nothing came in, and no sync is needed here. */
    pthread_mutex_lock(&il->lock);
    off_t end2 = lseek(il->fd, 0, SEEK_END);
    if (end2 > end1 &&
        (copy_range(il->fd, fd, end1, end2) != 0 || fsync(fd) != 0)) {
        pthread_mutex_unlock(&il->lock);
        goto fail;
    }
    if (rename(tmp, il->path) != 0) {
        pthread_mutex_unlock(&il->lock);
        goto fail;
    }
    close(il->fd);
    il->fd = fd;
    /* Until the directory is synced a crash may bring back the old file:
     * it holds all this file does, so nothing is lost.  The next
     * intent_sync makes the rename durable before anything newer. */
    il->dir_unsynced = 1;
    il->synced       = il->appended;   /* all of it is in the synced new file */
    /* A failed append before the marker is in the saved content file. */
    if (il->fails == il->mark_fails)
        il->failed = 0;
    pthread_mutex_unlock(&il->lock);
    return 0;

fail:
    fprintf(stderr, "liveraid: warning: cannot cut back the intent log "
                    "'%s': %s (it keeps growing until it can)\n",
            il->path, strerror(errno));
    if (fd >= 0) {
        close(fd);
        unlink(tmp);
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Sync, reset, open, close                                            */
/* ------------------------------------------------------------------ */

int intent_sync(lr_state *s)
{
    lr_intent *il = s->ilog;
    if (!il)
        return 0;

    /* Every record appended before this call must be on the disk when it
     * returns: wait for nobody else's sync, do one unless a sync that
     * started after them has finished.  The fsync runs on a duplicate,
     * without the lock: a compaction may replace il->fd meanwhile, and the
     * file this caller's records went to is the one that must reach the
     * disk.  After a compaction the directory comes first, once, under the
     * lock (every 300 s or so), so no caller can return before the rename
     * is durable. */
    int err = 0;
    pthread_mutex_lock(&il->lock);
    if (il->dir_unsynced) {
        if (metadata_fsync_parent_dir(il->path) == 0)
            il->dir_unsynced = 0;
        else
            err = errno;
    }
    uint64_t target = il->appended;
    int      need   = !err && il->synced < target;
    int      fd     = need ? dup(il->fd) : -1;
    if (need && fd < 0) {
        /* No descriptor to spare: sync under the lock instead. */
        if (fsync(il->fd) == 0)
            il->synced = target;
        else
            err = errno;
        need = 0;
    }
    pthread_mutex_unlock(&il->lock);

    if (need) {
        if (fsync(fd) != 0)
            err = errno;
        close(fd);
    }

    pthread_mutex_lock(&il->lock);
    if (need && !err && il->synced < target)
        il->synced = target;
    if (err)
        log_failed(il, "syncing", err);
    int failed = il->failed;
    pthread_mutex_unlock(&il->lock);
    return failed ? -1 : 0;
}

int intent_reset(lr_state *s)
{
    lr_intent *il = s->ilog;
    if (!il)
        return 0;

    char hdr[160];
    int  n = log_header(hdr, sizeof(hdr), (unsigned long long)s->generation);

    pthread_mutex_lock(&il->lock);
    int rc = 0;
    /* O_APPEND: after the truncate the header lands at offset 0. */
    if (ftruncate(il->fd, 0) != 0 || write_all(il->fd, hdr, (size_t)n) != 0 ||
        fsync(il->fd) != 0) {
        il->failed = 0;     /* report this failure even if one was reported before */
        log_failed(il, "resetting", errno);
        rc = -1;
    } else {
        il->failed     = 0;
        il->synced     = il->appended;
        il->mark_fails = il->fails;
    }
    pthread_mutex_unlock(&il->lock);
    return rc;
}

int intent_open(lr_state *s, const char *path)
{
    lr_intent *il = calloc(1, sizeof(*il));
    if (!il)
        return -1;
    snprintf(il->path, sizeof(il->path), "%s", path);
    il->fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (il->fd < 0) {
        fprintf(stderr, "liveraid: cannot open the intent log '%s': %s\n",
                path, strerror(errno));
        free(il);
        return -1;
    }
    pthread_mutex_init(&il->lock, NULL);
    s->ilog = il;
    if (intent_reset(s) != 0) {
        intent_close(s, 0);
        return -1;
    }
    return 0;
}

void intent_close(lr_state *s, int remove_file)
{
    lr_intent *il = s->ilog;
    if (!il)
        return;
    s->ilog = NULL;
    close(il->fd);
    if (remove_file && unlink(il->path) != 0 && errno != ENOENT)
        fprintf(stderr, "liveraid: cannot remove '%s': %s\n",
                il->path, strerror(errno));
    pthread_mutex_destroy(&il->lock);
    free(il);
}

/* ------------------------------------------------------------------ */
/* Recovery                                                            */
/* ------------------------------------------------------------------ */

/* Remember that parity at [start, start+count) may not match the data, the
 * blocks of `drive` (or LR_ALL_DRIVES) there having changed. */
static int add_dirty(lr_state *s, uint32_t start, uint32_t count,
                     unsigned drive)
{
    return state_add_recover_dirty(s, start, count, drive);
}

static int drop_file(lr_state *s, const char *vpath)
{
    lr_file *old = state_remove_file(s, vpath);
    if (!old)
        return 0;
    int rc = add_dirty(s, old->parity_pos_start, old->block_count,
                       old->drive_idx);
    lr_file_free(old);
    return rc;
}

/* Apply one record (CRC already checked and removed; text is modified).
 * Returns 0, or -1 if memory ran out. */
static int apply_record(lr_state *s, char *p)
{
    int err = 0;

    if (strncmp(p, "file|", 5) == 0) {
        char drive[64] = "";
        lr_file *f = metadata_parse_file(s, p + 5, &err, drive);
        if (!f) {
            if (err == LR_REC_REAL)
                fprintf(stderr, "intent: a file on drive '%s' would have a "
                                "path longer than %d bytes in the drive's "
                                "directory; not replayed\n", drive, PATH_MAX);
            return err == LR_REC_NOMEM ? -1 : 0;
        }
        uint32_t want = blocks_for_size((uint64_t)f->size, s->cfg.block_size);
        if (f->block_count > want)
            f->block_count = want;
        if (!metadata_vpath_ok(f->vpath, 0)) {
            /* Joined to the drive's directory it would name something
             * outside it.  Not replayed; its positions are recomputed. */
            fprintf(stderr, "intent: a file record for '%s' is not a valid "
                            "path; not replayed\n", f->vpath);
            int rc = add_dirty(s, f->parity_pos_start, f->block_count,
                               f->drive_idx);
            lr_file_free(f);
            return rc;
        }
        if (drop_file(s, f->vpath) != 0 ||
            add_dirty(s, f->parity_pos_start, f->block_count, f->drive_idx) != 0) {
            lr_file_free(f);
            return -1;
        }
        lr_symlink_free(state_remove_symlink(s, f->vpath));
        state_insert_file(s, f);
        return 0;
    }
    if (strncmp(p, "dir|", 4) == 0) {
        lr_dir *d = metadata_parse_dir(p + 4, &err);
        if (!d)
            return err == LR_REC_NOMEM ? -1 : 0;
        if (!metadata_vpath_ok(d->vpath, 1)) {
            lr_dir_free(d);
            return 0;
        }
        lr_dir_free(state_remove_dir(s, d->vpath));
        state_insert_dir(s, d);
        return 0;
    }
    if (strncmp(p, "symlink|", 8) == 0) {
        lr_symlink *sl = metadata_parse_symlink(p + 8, &err);
        if (!sl)
            return err == LR_REC_NOMEM ? -1 : 0;
        if (!metadata_vpath_ok(sl->vpath, 0)) {
            lr_symlink_free(sl);
            return 0;
        }
        lr_symlink_free(state_remove_symlink(s, sl->vpath));
        if (drop_file(s, sl->vpath) != 0) {
            lr_symlink_free(sl);
            return -1;
        }
        state_insert_symlink(s, sl);
        return 0;
    }
    if (strncmp(p, "unlink|", 7) == 0) {
        char *vpath = p + 7;
        metadata_unescape(vpath);
        lr_symlink_free(state_remove_symlink(s, vpath));
        return drop_file(s, vpath);
    }
    if (strncmp(p, "rmdir|", 6) == 0) {
        char *vpath = p + 6;
        metadata_unescape(vpath);
        lr_dir_free(state_remove_dir(s, vpath));
        return 0;
    }
    if (strncmp(p, "rename|", 7) == 0) {
        char *from = p + 7;
        char *to   = strchr(from, '|');
        if (!to)
            return 0;
        *to++ = '\0';
        metadata_unescape(from);
        metadata_unescape(to);
        if (strlen(from) >= PATH_MAX || strlen(to) >= PATH_MAX ||
            !metadata_vpath_ok(from, 0) || !metadata_vpath_ok(to, 0))
            return 0;
        /* Whatever was at the destination was replaced. */
        if (drop_file(s, to) != 0)
            return -1;
        lr_symlink_free(state_remove_symlink(s, to));
        lr_dir_free(state_remove_dir(s, to));
        return state_rename_tree(s, from, to);
    }
    if (strncmp(p, "gone|", 5) == 0)
        return metadata_parse_gone(s, p + 5);
    if (strncmp(p, "dirty|", 6) == 0) {
        char *end;
        unsigned long long start = strtoull(p + 6, &end, 10);
        if (*end != '|')
            return 0;
        unsigned long long count = strtoull(end + 1, &end, 10);
        if (count == 0 || start + count > (1ull << 32))
            return 0;
        /* The drive whose blocks changed; without one, or one this array
         * does not have, every drive's. */
        unsigned drive = LR_ALL_DRIVES;
        if (*end == '|')
            for (unsigned d = 0; d < s->drive_count; d++)
                if (strcmp(s->drives[d].name, end + 1) == 0)
                    drive = d;
        return add_dirty(s, (uint32_t)start, (uint32_t)count, drive);
    }
    return 0;   /* a record kind this build does not know: skip it */
}

/* Read the whole log.  Returns 0 and a malloc'd, NUL-terminated buffer. */
static int read_log(const char *path, int fd, char **out, size_t *out_len)
{
    size_t cap = 65536, len = 0;
    char  *buf = malloc(cap + 1);
    if (!buf)
        return -1;
    for (;;) {
        if (len == cap) {
            char *n = realloc(buf, cap * 2 + 1);
            if (!n) {
                free(buf);
                return -1;
            }
            buf = n;
            cap *= 2;
        }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "liveraid: cannot read the intent log '%s': %s\n",
                    path, strerror(errno));
            free(buf);
            return -1;
        }
        if (n == 0)
            break;
        len += (size_t)n;
    }
    buf[len] = '\0';
    *out     = buf;
    *out_len = len;
    return 0;
}

/*
 * Apply the records in buf that follow the content file that was loaded:
 * those after the marker of its generation (the header counts as the first
 * marker), and everything after them.  Records before it are in that
 * content file already.  Sets out->replayed if that point was found.
 * Returns 0, or -1 if memory ran out.
 */
static int replay(lr_state *s, char *buf, size_t len, uint64_t first_gen,
                  lr_intent_recovery *out)
{
    size_t pos = 0;
    int    lineno = 0;
    int    applying = first_gen == s->generation;

    if (applying)
        out->replayed = 1;

    while (pos < len) {
        char *line = buf + pos;
        char *nl   = memchr(line, '\n', len - pos);
        if (!nl) {
            out->torn = 1;      /* the last append did not finish */
            break;
        }
        size_t raw = (size_t)(nl - line);
        pos += raw + 1;
        lineno++;
        *nl = '\0';

        if (line[0] == '#' || line[0] == '\0')
            continue;

        /* RECORD|CRC */
        char *bar = raw >= 9 ? line + raw - 9 : NULL;
        if (!bar || *bar != '|' ||
            (uint32_t)strtoul(bar + 1, NULL, 16) !=
                metadata_crc32(line, (size_t)(bar - line))) {
            /* Damaged.  Nothing after it can be trusted to follow from
             * what came before. */
            out->torn = 1;
            if (pos < len)
                fprintf(stderr,
                        "liveraid: intent log: line %d is damaged; it and "
                        "the %zu byte(s) after it were not applied\n",
                        lineno, len - pos);
            break;
        }
        *bar = '\0';

        if (strncmp(line, "gen|", 4) == 0) {
            if (strtoull(line + 4, NULL, 10) == s->generation) {
                applying      = 1;
                out->replayed = 1;
            }
            continue;
        }
        if (!applying)
            continue;
        if (apply_record(s, line) != 0)
            return -1;
        if (strncmp(line, "dirty|", 6) == 0)
            out->dirty++;
        else
            out->records++;
    }
    return 0;
}

/*
 * Make each file record agree with its real file, where that file can be
 * seen.  After a crash the record is as old as the last log entry for the
 * file, and writes that only changed the size within its last block were
 * never logged.  A file that is not there is left alone: its drive may
 * simply be missing.
 *
 * Shrinks are applied at once; files that need more positions than they
 * have are queued in `grow` for after the allocators have been rebuilt.
 */
static int reconcile_sizes(lr_state *s, lr_file ***grow_out, unsigned *ngrow_out,
                           lr_intent_recovery *out)
{
    uint32_t  bs = s->cfg.block_size;
    lr_file **grow = NULL;
    unsigned  ngrow = 0, capgrow = 0;

    for (lr_list_node *node = lr_list_head(&s->file_list); node; node = node->next) {
        lr_file *f = (lr_file *)node->data;
        struct stat st;
        if (lstat(f->real_path, &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        if ((int64_t)st.st_size == f->size)
            continue;

        int64_t  old_size   = f->size;
        uint32_t old_blocks = f->block_count;
        uint32_t new_blocks = blocks_for_size((uint64_t)st.st_size, bs);

        /* Parity from the first block that differs to the end of what the
         * file had. */
        int64_t  common = old_size < (int64_t)st.st_size ? old_size : (int64_t)st.st_size;
        uint32_t first  = (uint32_t)(common / bs);
        if (first < old_blocks &&
            add_dirty(s, f->parity_pos_start + first, old_blocks - first,
                      f->drive_idx) != 0) {
            free(grow);
            return -1;
        }

        f->size       = (int64_t)st.st_size;
        f->mtime_sec  = st.st_mtim.tv_sec;
        f->mtime_nsec = st.st_mtim.tv_nsec;
        out->resized++;

        if (new_blocks <= old_blocks) {
            f->block_count = new_blocks;
            continue;
        }
        if (ngrow == capgrow) {
            unsigned ncap = capgrow ? capgrow * 2 : 16;
            lr_file **n = realloc(grow, ncap * sizeof(*n));
            if (!n) {
                free(grow);
                return -1;
            }
            grow    = n;
            capgrow = ncap;
        }
        grow[ngrow++] = f;
    }
    *grow_out  = grow;
    *ngrow_out = ngrow;
    return 0;
}

int intent_recover(lr_state *s, const char *path, lr_intent_recovery *out)
{
    memset(out, 0, sizeof(*out));

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT)
            return 0;       /* the last shutdown was clean, or the array is new */
        fprintf(stderr, "liveraid: cannot open the intent log '%s': %s\n",
                path, strerror(errno));
        return -1;
    }
    out->found = 1;

    char  *buf = NULL;
    size_t len = 0;
    int rc = read_log(path, fd, &buf, &len);
    close(fd);
    if (rc != 0)
        return -1;

    /* Header: the magic line, then the generation the records follow. */
    size_t   mlen = strlen(LOG_MAGIC);
    uint64_t gen  = 0;
    int      have_gen = 0;
    if (len >= mlen && memcmp(buf, LOG_MAGIC, mlen) == 0 &&
        strncmp(buf + mlen, "# generation:", 13) == 0 &&
        memchr(buf + mlen, '\n', len - mlen) != NULL) {
        gen      = strtoull(buf + mlen + 13, NULL, 10);
        have_gen = 1;
    }

    /* Left by another boot (or it does not say): the machine went down,
     * not just this process, and records not yet synced may be lost. */
    out->other_boot = 1;
    if (have_gen) {
        char  *l2  = (char *)memchr(buf + mlen, '\n', len - mlen) + 1;
        size_t rem = len - (size_t)(l2 - buf);
        char   now[48];
        boot_id(now);
        size_t bl = strlen(now);
        if (now[0] && rem > 8 + bl && strncmp(l2, "# boot: ", 8) == 0 &&
            memcmp(l2 + 8, now, bl) == 0 && l2[8 + bl] == '\n')
            out->other_boot = 0;
    }

    if (have_gen && gen <= s->generation) {
        /* The header's generation or a later marker matches the content
         * file, or (all of the log is older) nothing does. */
        if (replay(s, buf, len, gen, out) != 0) {
            free(buf);
            fprintf(stderr, "liveraid: out of memory replaying the intent log\n");
            return -1;
        }
    } else if (have_gen && gen > s->generation) {
        /* The log follows a content file newer than the one that could be
         * loaded (that copy is missing or damaged).  Its records describe
         * changes to a state we do not have. */
        fprintf(stderr,
                "liveraid: WARNING: the intent log follows content generation "
                "%llu but the newest usable content file is generation %llu. "
                "The log cannot be applied; changes made after that content "
                "file was written are not in the file table.\n",
                (unsigned long long)gen, (unsigned long long)s->generation);
    }
    free(buf);

    lr_file **grow = NULL;
    unsigned  ngrow = 0;
    if (reconcile_sizes(s, &grow, &ngrow, out) != 0) {
        fprintf(stderr, "liveraid: out of memory recovering from the intent log\n");
        return -1;
    }

    /* The allocators the content file described are out of date by every
     * replayed record: derive them from the file records instead. */
    state_rebuild_allocators(s);

    rc = 0;
    for (unsigned i = 0; i < ngrow && rc == 0; i++) {
        lr_file *f = grow[i];
        lr_pos_allocator *pa = &s->drives[f->drive_idx].pos_alloc;
        uint32_t want = blocks_for_size((uint64_t)f->size, s->cfg.block_size);

        if (f->block_count > 0)
            free_positions(pa, f->parity_pos_start, f->block_count);
        uint32_t pos = alloc_positions(pa, want);
        if (pos == UINT32_MAX) {
            fprintf(stderr, "liveraid: parity namespace exhausted for %s\n",
                    f->vpath);
            f->block_count = 0;
            continue;
        }
        f->parity_pos_start = pos;
        f->block_count      = want;
        rc = add_dirty(s, pos, want, f->drive_idx);
    }
    free(grow);
    if (rc != 0) {
        fprintf(stderr, "liveraid: out of memory recovering from the intent log\n");
        return -1;
    }

    /* Records made since the content file was saved carry numbers from
     * past its next_ino. */
    if (state_check_inos(s) < 0) {
        fprintf(stderr, "liveraid: out of memory recovering from the intent log\n");
        return -1;
    }

    state_rebuild_pos_indexes(s);
    return 0;
}
