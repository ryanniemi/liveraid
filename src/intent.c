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
    il->unsynced = 1;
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

/* ------------------------------------------------------------------ */
/* Sync, reset, open, close                                            */
/* ------------------------------------------------------------------ */

int intent_sync(lr_state *s)
{
    lr_intent *il = s->ilog;
    if (!il)
        return 0;

    pthread_mutex_lock(&il->lock);
    int failed  = il->failed;
    int pending = il->unsynced;
    il->unsynced = 0;       /* records appended during the fsync set it again */
    pthread_mutex_unlock(&il->lock);

    if (failed)
        return -1;
    if (pending && fsync(il->fd) != 0) {
        int err = errno;
        pthread_mutex_lock(&il->lock);
        log_failed(il, "syncing", err);
        pthread_mutex_unlock(&il->lock);
        return -1;
    }
    return 0;
}

int intent_reset(lr_state *s)
{
    lr_intent *il = s->ilog;
    if (!il)
        return 0;

    char hdr[96];
    int  n = snprintf(hdr, sizeof(hdr), LOG_MAGIC "# generation: %llu\n",
                      (unsigned long long)s->generation);

    pthread_mutex_lock(&il->lock);
    int rc = 0;
    /* O_APPEND: after the truncate the header lands at offset 0. */
    if (ftruncate(il->fd, 0) != 0 || write_all(il->fd, hdr, (size_t)n) != 0 ||
        fsync(il->fd) != 0) {
        il->failed = 0;     /* report this failure even if one was reported before */
        log_failed(il, "resetting", errno);
        rc = -1;
    } else {
        il->failed   = 0;
        il->unsynced = 0;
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
    il->fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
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

/* Remember that parity at [start, start+count) may not match the data. */
static int add_dirty(lr_state *s, uint32_t start, uint32_t count)
{
    if (count == 0)
        return 0;
    if (s->recover_dirty_count == s->recover_dirty_cap) {
        unsigned ncap = s->recover_dirty_cap ? s->recover_dirty_cap * 2 : 64;
        lr_extent *n = realloc(s->recover_dirty, ncap * sizeof(*n));
        if (!n)
            return -1;
        s->recover_dirty     = n;
        s->recover_dirty_cap = ncap;
    }
    s->recover_dirty[s->recover_dirty_count].start = start;
    s->recover_dirty[s->recover_dirty_count].count = count;
    s->recover_dirty_count++;
    return 0;
}

static int drop_file(lr_state *s, const char *vpath)
{
    lr_file *old = state_remove_file(s, vpath);
    if (!old)
        return 0;
    int rc = add_dirty(s, old->parity_pos_start, old->block_count);
    free(old);
    return rc;
}

/* Apply one record (CRC already checked and removed; text is modified).
 * Returns 0, or -1 if memory ran out. */
static int apply_record(lr_state *s, char *p)
{
    int err = 0;

    if (strncmp(p, "file|", 5) == 0) {
        lr_file *f = metadata_parse_file(s, p + 5, &err, NULL);
        if (!f)
            return err == LR_REC_NOMEM ? -1 : 0;
        uint32_t want = blocks_for_size((uint64_t)f->size, s->cfg.block_size);
        if (f->block_count > want)
            f->block_count = want;
        if (drop_file(s, f->vpath) != 0 ||
            add_dirty(s, f->parity_pos_start, f->block_count) != 0) {
            free(f);
            return -1;
        }
        free(state_remove_symlink(s, f->vpath));
        state_insert_file(s, f);
        return 0;
    }
    if (strncmp(p, "dir|", 4) == 0) {
        lr_dir *d = metadata_parse_dir(p + 4, &err);
        if (!d)
            return err == LR_REC_NOMEM ? -1 : 0;
        free(state_remove_dir(s, d->vpath));
        state_insert_dir(s, d);
        return 0;
    }
    if (strncmp(p, "symlink|", 8) == 0) {
        lr_symlink *sl = metadata_parse_symlink(p + 8, &err);
        if (!sl)
            return err == LR_REC_NOMEM ? -1 : 0;
        free(state_remove_symlink(s, sl->vpath));
        if (drop_file(s, sl->vpath) != 0) {
            free(sl);
            return -1;
        }
        state_insert_symlink(s, sl);
        return 0;
    }
    if (strncmp(p, "unlink|", 7) == 0) {
        char *vpath = p + 7;
        metadata_unescape(vpath);
        free(state_remove_symlink(s, vpath));
        return drop_file(s, vpath);
    }
    if (strncmp(p, "rmdir|", 6) == 0) {
        char *vpath = p + 6;
        metadata_unescape(vpath);
        free(state_remove_dir(s, vpath));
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
        if (strlen(from) >= PATH_MAX || strlen(to) >= PATH_MAX)
            return 0;
        /* Whatever was at the destination was replaced. */
        if (drop_file(s, to) != 0)
            return -1;
        free(state_remove_symlink(s, to));
        free(state_remove_dir(s, to));
        state_rename_tree(s, from, to);
        return 0;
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
 * Apply the records in buf.  Returns 0, or -1 if memory ran out.
 */
static int replay(lr_state *s, char *buf, size_t len, lr_intent_recovery *out)
{
    size_t pos = 0;
    int    lineno = 0;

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

        if (apply_record(s, line) != 0)
            return -1;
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
            add_dirty(s, f->parity_pos_start + first, old_blocks - first) != 0) {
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

    if (have_gen && gen == s->generation) {
        if (replay(s, buf, len, out) != 0) {
            free(buf);
            fprintf(stderr, "liveraid: out of memory replaying the intent log\n");
            return -1;
        }
        out->replayed = 1;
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
    /* gen < generation: the crash came after the content file was saved and
     * before the log was reset; everything in it is already in the file. */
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
        rc = add_dirty(s, pos, want);
    }
    free(grow);
    if (rc != 0) {
        fprintf(stderr, "liveraid: out of memory recovering from the intent log\n");
        return -1;
    }

    for (unsigned d = 0; d < s->drive_count; d++)
        state_rebuild_pos_index(s, d);
    return 0;
}
