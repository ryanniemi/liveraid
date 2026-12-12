#define _GNU_SOURCE   /* for open_memstream */
#include "metadata.h"
#include "state.h"
#include "alloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdint.h>
#include <libgen.h>
#include <pthread.h>

#define META_VERSION 2

/* ------------------------------------------------------------------ */
/* Field escaping                                                      */
/* ------------------------------------------------------------------ */

/*
 * Names may contain any byte except NUL and '/', including the record
 * delimiters.  Written form: "\\" = backslash, "\p" = '|', "\n" = newline.
 * The escaped text contains neither '|' nor newline, so records can still be
 * split on those before unescaping.
 */
static void put_escaped(FILE *f, const char *str)
{
    for (; *str; str++) {
        switch (*str) {
        case '\\': fputs("\\\\", f); break;
        case '|':  fputs("\\p",  f); break;
        case '\n': fputs("\\n",  f); break;
        default:   fputc(*str, f);  break;
        }
    }
}

/* Reverse put_escaped in place.  Unknown sequences are kept verbatim. */
static void unescape(char *str)
{
    char *out = str;
    for (const char *in = str; *in; in++) {
        if (in[0] == '\\' && in[1] == '\\')     { *out++ = '\\'; in++; }
        else if (in[0] == '\\' && in[1] == 'p')  { *out++ = '|';  in++; }
        else if (in[0] == '\\' && in[1] == 'n')  { *out++ = '\n'; in++; }
        else                                     *out++ = *in;
    }
    *out = '\0';
}

/* ------------------------------------------------------------------ */
/* CRC32 (IEEE 802.3 / zlib polynomial)                                */
/* ------------------------------------------------------------------ */

static uint32_t crc32_table[256];

static void crc32_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        crc32_table[i] = c;
    }
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    /* Called from several threads (the journal worker, FUSE callbacks
     * logging intents). */
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, crc32_init);
    for (size_t i = 0; i < len; i++)
        crc = crc32_table[(crc ^ data[i]) & 0xFFU] ^ (crc >> 8);
    return crc;
}

/* ------------------------------------------------------------------ */
/* Load                                                                */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Records                                                             */
/* ------------------------------------------------------------------ */

int metadata_vpath_ok(const char *vpath, int root_ok)
{
    if (vpath[0] != '/')
        return 0;
    if (vpath[1] == '\0')
        return root_ok;
    const char *c = vpath + 1;
    for (;;) {
        const char *e = strchr(c, '/');
        size_t n = e ? (size_t)(e - c) : strlen(c);
        if (n == 0 || (n == 1 && c[0] == '.') ||
            (n == 2 && c[0] == '.' && c[1] == '.'))
            return 0;
        if (!e)
            return 1;
        c = e + 1;
    }
}

/* An inode number field (see LR_INO_ROOT): 0, for one to be handed out,
 * when it is missing or is not a number a record can have. */
static uint64_t parse_ino(const char *f)
{
    if (!f || *f < '0' || *f > '9')
        return 0;
    char *end;
    errno = 0;
    unsigned long long v = strtoull(f, &end, 10);
    if (errno || *end != '\0' || v <= LR_INO_ROOT || v >= LR_INO_IMPLICIT)
        return 0;
    return (uint64_t)v;
}

/* Split off the next '|'-separated field of *p; NULL when there is none. */
static char *next_field(char **p)
{
    char *tok = *p;
    if (!tok)
        return NULL;
    char *bar = strchr(tok, '|');
    if (bar) {
        *bar = '\0';
        *p = bar + 1;
    } else {
        *p = NULL;
    }
    return tok;
}

lr_file *metadata_parse_file(lr_state *s, char *fields, int *err,
                             char *drive_name_out)
{
    char *p = fields;
    char *drive_name = next_field(&p);
    char *vpath      = next_field(&p);
    char *size_s     = next_field(&p);
    char *pos_s      = next_field(&p);
    char *cnt_s      = next_field(&p);
    char *mtime_s    = next_field(&p);
    char *mtime_ns_s = next_field(&p);
    char *mode_s     = next_field(&p);
    char *uid_s      = next_field(&p);
    char *gid_s      = next_field(&p);
    char *ino_s      = next_field(&p);

    if (drive_name_out)
        drive_name_out[0] = '\0';
    if (!gid_s) {
        *err = LR_REC_SHORT;
        return NULL;
    }
    unescape(vpath);

    unsigned drive_idx = UINT32_MAX;
    for (unsigned i = 0; i < s->drive_count; i++) {
        if (strcmp(s->drives[i].name, drive_name) == 0) {
            drive_idx = i;
            break;
        }
    }
    if (drive_idx == UINT32_MAX) {
        if (drive_name_out)
            snprintf(drive_name_out, 64, "%s", drive_name);
        *err = LR_REC_DRIVE;
        return NULL;
    }
    if (strlen(vpath) >= PATH_MAX) {
        *err = LR_REC_LONG;
        return NULL;
    }
    /* The real path would be cut short, and name some other file. */
    const char *rel = vpath[0] == '/' ? vpath + 1 : vpath;
    if (strlen(s->drives[drive_idx].dir) + strlen(rel) >= PATH_MAX) {
        *err = LR_REC_REAL;
        if (drive_name_out)
            snprintf(drive_name_out, 64, "%s", drive_name);
        return NULL;
    }

    lr_file *file = lr_file_new(s, drive_idx, vpath);
    if (!file) {
        *err = LR_REC_NOMEM;
        return NULL;
    }

    file->size             = (int64_t)strtoll(size_s, NULL, 10);
    file->parity_pos_start = (uint32_t)strtoul(pos_s, NULL, 10);
    file->block_count      = (uint32_t)strtoul(cnt_s, NULL, 10);
    file->mtime_sec        = (time_t)strtoll(mtime_s, NULL, 10);
    file->mtime_nsec       = strtol(mtime_ns_s, NULL, 10);
    file->mode             = (mode_t)strtoul(mode_s, NULL, 8); /* octal */
    file->uid              = (uid_t) strtoul(uid_s,  NULL, 10);
    file->gid              = (gid_t) strtoul(gid_s,  NULL, 10);
    file->ino              = parse_ino(ino_s);
    return file;
}

lr_dir *metadata_parse_dir(char *fields, int *err)
{
    char *p = fields;
    char *vpath      = next_field(&p);
    char *mode_s     = next_field(&p);
    char *uid_s      = next_field(&p);
    char *gid_s      = next_field(&p);
    char *mtime_s    = next_field(&p);
    char *mtime_ns_s = next_field(&p);
    char *ino_s      = next_field(&p);

    if (!mtime_ns_s) {
        *err = LR_REC_SHORT;
        return NULL;
    }
    unescape(vpath);
    if (strlen(vpath) >= PATH_MAX) {
        *err = LR_REC_LONG;
        return NULL;
    }

    lr_dir *dir = lr_dir_new(vpath);
    if (!dir) {
        *err = LR_REC_NOMEM;
        return NULL;
    }
    dir->mode       = (mode_t)strtoul(mode_s,    NULL, 8);
    dir->uid        = (uid_t) strtoul(uid_s,     NULL, 10);
    dir->gid        = (gid_t) strtoul(gid_s,     NULL, 10);
    dir->mtime_sec  = (time_t)strtoll(mtime_s,   NULL, 10);
    dir->mtime_nsec = strtol(mtime_ns_s,         NULL, 10);
    dir->ino        = parse_ino(ino_s);
    if (!dir->mode)
        dir->mode = S_IFDIR | 0755;
    return dir;
}

lr_symlink *metadata_parse_symlink(char *fields, int *err)
{
    char *p = fields;
    char *vpath      = next_field(&p);
    char *target     = next_field(&p);
    char *mtime_s    = next_field(&p);
    char *mtime_ns_s = next_field(&p);
    char *uid_s      = next_field(&p);
    char *gid_s      = next_field(&p);
    char *ino_s      = next_field(&p);

    if (!gid_s) {
        *err = LR_REC_SHORT;
        return NULL;
    }
    unescape(vpath);
    unescape(target);
    if (strlen(vpath) >= PATH_MAX || strlen(target) >= PATH_MAX) {
        *err = LR_REC_LONG;
        return NULL;
    }

    lr_symlink *sl = lr_symlink_new(vpath, target);
    if (!sl) {
        *err = LR_REC_NOMEM;
        return NULL;
    }
    sl->mtime_sec  = (time_t)strtoll(mtime_s,    NULL, 10);
    sl->mtime_nsec = strtol(mtime_ns_s,           NULL, 10);
    sl->uid        = (uid_t)strtoul(uid_s,        NULL, 10);
    sl->gid        = (gid_t)strtoul(gid_s,        NULL, 10);
    sl->ino        = parse_ino(ino_s);
    return sl;
}

void metadata_put_file(FILE *out, const lr_state *s, const lr_file *file)
{
    fprintf(out, "file|%s|", s->drives[file->drive_idx].name);
    put_escaped(out, file->vpath);
    fprintf(out, "|%lld|%u|%u|%lld|%ld|%o|%u|%u|%llu",
            (long long)file->size,
            file->parity_pos_start,
            file->block_count,
            (long long)file->mtime_sec,
            file->mtime_nsec,
            (unsigned)file->mode,
            (unsigned)file->uid,
            (unsigned)file->gid,
            (unsigned long long)file->ino);
}

void metadata_put_dir(FILE *out, const lr_dir *dir)
{
    fputs("dir|", out);
    put_escaped(out, dir->vpath);
    fprintf(out, "|%o|%u|%u|%lld|%ld|%llu",
            (unsigned)dir->mode,
            (unsigned)dir->uid,
            (unsigned)dir->gid,
            (long long)dir->mtime_sec,
            dir->mtime_nsec,
            (unsigned long long)dir->ino);
}

void metadata_put_symlink(FILE *out, const lr_symlink *sl)
{
    fputs("symlink|", out);
    put_escaped(out, sl->vpath);
    fputc('|', out);
    put_escaped(out, sl->target);
    fprintf(out, "|%lld|%ld|%u|%u|%llu",
            (long long)sl->mtime_sec, sl->mtime_nsec,
            (unsigned)sl->uid, (unsigned)sl->gid,
            (unsigned long long)sl->ino);
}

void metadata_put_gone(FILE *out, const lr_state *s, const lr_gone *g)
{
    fputs("gone|", out);
    put_escaped(out, s->drives[g->drive].name);
    fputc('|', out);
    put_escaped(out, g->vpath);
}

int metadata_parse_gone(lr_state *s, char *fields)
{
    char *p     = fields;
    char *dname = next_field(&p);
    char *vpath = next_field(&p);
    if (!vpath)
        return 0;
    unescape(dname);
    unescape(vpath);
    if (strlen(vpath) >= PATH_MAX || !metadata_vpath_ok(vpath, 0))
        return 0;
    for (unsigned d = 0; d < s->drive_count; d++)
        if (strcmp(s->drives[d].name, dname) == 0)
            return state_add_gone(s, vpath, d);
    return 0;
}

void metadata_put_escaped(FILE *out, const char *str)
{
    put_escaped(out, str);
}

void metadata_unescape(char *str)
{
    unescape(str);
}

uint32_t metadata_crc32(const void *buf, size_t len)
{
    return crc32_update(0xFFFFFFFFU, buf, len) ^ 0xFFFFFFFFU;
}

uint32_t metadata_crc32_update(uint32_t crc, const void *buf, size_t len)
{
    /* Pre- and post-conditioned, so pieces chain: crc32(a+b) ==
     * update(update(0, a), b). */
    return crc32_update(crc ^ 0xFFFFFFFFU, buf, len) ^ 0xFFFFFFFFU;
}

/*
 * One copy of the content file, read into memory and checked before any of
 * it is believed.
 */
typedef struct {
    char       *buf;
    size_t      len;
    int         err;        /* 0 = read; otherwise the errno (ENOENT = absent) */
    int         valid;      /* complete, and the CRC footer matches */
    const char *why;        /* what is wrong with it, when !valid */
    uint64_t    generation;
} content_copy;

static void copy_read(const char *path, content_copy *c)
{
    memset(c, 0, sizeof(*c));

    FILE *f = fopen(path, "r");
    if (!f) {
        c->err = errno ? errno : EIO;
        return;
    }
    size_t cap = 0;
    for (;;) {
        if (c->len == cap) {
            size_t ncap = cap ? cap * 2 : 65536;
            char *nb = realloc(c->buf, ncap);
            if (!nb) {
                c->err = ENOMEM;
                break;
            }
            c->buf = nb;
            cap    = ncap;
        }
        size_t n = fread(c->buf + c->len, 1, cap - c->len, f);
        c->len += n;
        if (n == 0) {
            if (ferror(f))
                c->err = errno ? errno : EIO;
            break;
        }
    }
    fclose(f);
    if (c->err) {
        free(c->buf);
        c->buf = NULL;
        c->len = 0;
    }
}

/*
 * A copy is usable only if it ends with a `# crc32:` footer that matches
 * everything before it.  A copy cut short by a full disk or a crash has no
 * footer; one with a flipped bit has the wrong one.  Neither may be loaded:
 * the state built from it would be saved over the good copies.  Nor may a
 * file that does not start with the `# liveraid content` line.
 */
static void copy_validate(content_copy *c)
{
    uint32_t crc = 0xFFFFFFFFU;
    size_t   pos = 0;

    static const char magic[] = "# liveraid content\n";
    if (c->len < sizeof(magic) - 1 || memcmp(c->buf, magic, sizeof(magic) - 1) != 0) {
        c->why = "not a liveraid content file";
        return;
    }

    while (pos < c->len) {
        const char *line = c->buf + pos;
        const char *nl   = memchr(line, '\n', c->len - pos);
        size_t      raw  = nl ? (size_t)(nl - line) + 1 : c->len - pos;

        if (raw >= 8 && memcmp(line, "# crc32:", 8) == 0) {
            char num[32];
            size_t n = raw - 8 < sizeof(num) - 1 ? raw - 8 : sizeof(num) - 1;
            memcpy(num, line + 8, n);
            num[n] = '\0';
            uint32_t stored = (uint32_t)strtoul(num, NULL, 16);
            if (stored == (crc ^ 0xFFFFFFFFU))
                c->valid = 1;
            else
                c->why = "CRC mismatch (corrupt)";
            return;
        }
        if (raw > 14 && memcmp(line, "# generation:", 13) == 0) {
            char num[32];
            size_t n = raw - 13 < sizeof(num) - 1 ? raw - 13 : sizeof(num) - 1;
            memcpy(num, line + 13, n);
            num[n] = '\0';
            c->generation = strtoull(num, NULL, 10);
        }
        crc = crc32_update(crc, (const uint8_t *)line, raw);
        pos += raw;
    }
    c->why = "no CRC footer (truncated)";
}

/* Is there a record of any kind at vpath already? */
static int record_taken(lr_state *s, const char *vpath)
{
    return state_find_file(s, vpath) || state_find_dir(s, vpath) ||
           state_find_symlink(s, vpath);
}

int metadata_load(lr_state *s)
{
    FILE  *f = NULL;
    char  *line = NULL;     /* getline buffer: escaped records can exceed PATH_MAX */
    size_t line_cap = 0;
    ssize_t nread;
    int    lineno = 0;
    unsigned i;
    int    rc = 0;

    s->content_loaded = 0;

    /* Read and check every copy, then load the newest one that is intact.
     * "The first file that opens" is not good enough: a copy that missed a
     * save, was cut short, or is damaged would win over a good one and then
     * be written over it. */
    unsigned      ncopies = s->cfg.content_count;
    content_copy *copies  = calloc(ncopies ? ncopies : 1, sizeof(*copies));
    if (!copies)
        return -1;

    int best = -1, present = 0;
    for (i = 0; i < ncopies; i++) {
        copy_read(s->cfg.content_paths[i], &copies[i]);
        if (copies[i].err == ENOENT)
            continue;
        present++;
        if (copies[i].err)
            continue;
        copy_validate(&copies[i]);
        if (copies[i].valid &&
            (best < 0 || copies[i].generation > copies[best].generation))
            best = (int)i;
    }

    if (!present) {
        /* No content file anywhere: a new array (the caller checks that
         * nothing else says otherwise). */
        free(copies);
        return 0;
    }

    for (i = 0; i < ncopies; i++) {
        const content_copy *c = &copies[i];
        const char *path = s->cfg.content_paths[i];
        if ((int)i == best)
            continue;
        if (c->err == ENOENT) {
            if (best >= 0)
                fprintf(stderr, "metadata: content copy '%s' is missing; it "
                                "will be written at the next save\n", path);
        } else if (c->err) {
            fprintf(stderr, "metadata: cannot read content file '%s': %s\n",
                    path, strerror(c->err));
        } else if (!c->valid) {
            fprintf(stderr, "metadata: content file '%s' is not usable: %s\n",
                    path, c->why);
        } else if (c->generation < copies[best].generation) {
            fprintf(stderr, "metadata: content copy '%s' is out of date "
                            "(generation %llu, newest is %llu); it will be "
                            "rewritten at the next save\n", path,
                    (unsigned long long)c->generation,
                    (unsigned long long)copies[best].generation);
        }
    }

    if (best < 0) {
        fprintf(stderr,
                "metadata: no usable content file.  Restore a good copy; "
                "nothing has been changed.  (To start a new, empty array "
                "instead, remove the damaged file(s) and the parity files.)\n");
        for (i = 0; i < ncopies; i++)
            free(copies[i].buf);
        free(copies);
        return -1;
    }

    unsigned content_idx = (unsigned)best;
    f = fmemopen(copies[best].buf, copies[best].len, "r");
    if (!f) {
        for (i = 0; i < ncopies; i++)
            free(copies[i].buf);
        free(copies);
        return -1;
    }

    uint32_t file_block_size = s->cfg.block_size;
    int      seen_levels = 0, seen_valid = 0;
    unsigned saved_drive_idx = 0;       /* ordinal of the next drive_next_free line */
    unsigned unknown_files = 0;
    char     unknown_name[64] = "";
    unsigned long_files = 0;
    char     long_name[64] = "";
    /* Files whose stored positions cannot be trusted (see below). */
    struct load_fix { lr_file *f; uint32_t start, count, want; } *fix = NULL;
    size_t   nfix = 0, capfix = 0;

    while ((nread = getline(&line, &line_cap, f)) != -1) {
        lineno++;
        size_t raw_len = (size_t)nread;  /* includes '\n' if present */
        char *p = line;

        /* The footer was checked by copy_validate; nothing follows it. */
        if (strncmp(p, "# crc32:", 8) == 0)
            break;

        /* Strip newline */
        size_t len = raw_len;
        if (len > 0 && p[len-1] == '\n') p[len-1] = '\0';
        if (len > 1 && p[len-2] == '\r') p[len-2] = '\0';

        /* Parse known header directives before skipping all '#' lines */
        if (strncmp(p, "# version:", 10) == 0) {
            long v = strtol(p + 10, NULL, 10);
            if (v > META_VERSION) {
                fprintf(stderr, "metadata: '%s' is content format version %ld; "
                                "this liveraid understands up to %d\n",
                        s->cfg.content_paths[content_idx], v, META_VERSION);
                rc = -1;
                break;
            }
            continue;
        }
        if (strncmp(p, "# generation:", 13) == 0) {
            s->generation = strtoull(p + 13, NULL, 10);
            continue;
        }
        if (strncmp(p, "# array_id:", 11) == 0) {
            char id[64] = "";
            if (sscanf(p + 11, "%63s", id) == 1 && strlen(id) == 32)
                memcpy(s->array_id, id, 33);
            continue;
        }
        if (strncmp(p, "# blocksize:", 12) == 0) {
            unsigned long bs = strtoul(p + 12, NULL, 10);
            if (bs != s->cfg.block_size) {
                /* Every position, and so every byte of parity, is laid out
                 * in units of the block size the array was created with. */
                fprintf(stderr,
                        "metadata: this array was created with blocksize %lu "
                        "KiB but the config says %u KiB.  The block size of "
                        "an existing array cannot be changed; put the old "
                        "value back.\n",
                        bs / 1024, s->cfg.block_size / 1024);
                rc = -1;
                break;
            }
            continue;
        }
        if (strncmp(p, "# parity_levels:", 16) == 0) {
            s->parity_known = (unsigned)strtoul(p + 16, NULL, 10);
            if (s->parity_known > LR_LEV_MAX)
                s->parity_known = LR_LEV_MAX;
            seen_levels = 1;
            continue;
        }
        if (strncmp(p, "# parity_valid:", 15) == 0) {
            char *q = p + 15, *end;
            s->parity_valid = 0;
            for (;;) {
                unsigned long lv = strtoul(q, &end, 10);
                if (end == q)
                    break;
                if (lv >= 1 && lv <= LR_LEV_MAX)
                    s->parity_valid |= 1u << (lv - 1);
                q = end;
            }
            seen_valid = 1;
            continue;
        }
        if (strncmp(p, "# drive_next_free:", 18) == 0) {
            char dname[64], num[16], extra;
            unsigned long long nfv = 0;
            char *nend = NULL;
            int got = sscanf(p + 18, "%63s %15s %c", dname, num, &extra);
            if (got == 2 && num[0] >= '0' && num[0] <= '9')
                nfv = strtoull(num, &nend, 10);
            if (got != 2 || !nend || *nend != '\0' || nfv > UINT32_MAX) {
                fprintf(stderr, "metadata: line %d: bad drive_next_free line; "
                                "skipped\n", lineno);
                continue;
            }
            uint32_t nfp = (uint32_t)nfv;
            for (unsigned di = 0; di < s->drive_count; di++) {
                if (strcmp(s->drives[di].name, dname) == 0) {
                    if (nfp > s->drives[di].pos_alloc.next_free)
                        s->drives[di].pos_alloc.next_free = nfp;
                    /* These lines are written in config order, and a
                     * drive's weight in parity is fixed by its place in
                     * that order.  A drive that has held data and now
                     * sits somewhere else (a `data` line before it was
                     * removed, inserted or moved) no longer matches any
                     * parity written so far. */
                    if (di != saved_drive_idx && nfp > 0)
                        s->drive_order_changed = 1;
                    break;
                }
            }
            saved_drive_idx++;
            continue;
        }
        if (strcmp(p, "# checksums: suspect") == 0) {
            s->sums_suspect = 1;
            continue;
        }
        if (strncmp(p, "# next_ino:", 11) == 0) {
            /* Records read so far got numbers from next_ino if theirs were
             * missing: a header after them would be out of place, and
             * state_check_inos sorts out what that leaves. */
            char *end;
            unsigned long long v = strtoull(p + 11, &end, 10);
            if (end != p + 11 && v < LR_INO_IMPLICIT && v > s->next_ino)
                s->next_ino = v;
            continue;
        }
        /* Skip remaining comments/empty lines */
        if (p[0] == '#' || p[0] == '\0')
            continue;

        /* Directory records: dir|VPATH|MODE|UID|GID|MTIME_SEC|MTIME_NSEC|INO */
        if (strncmp(p, "dir|", 4) == 0) {
            int err;
            lr_dir *dir = metadata_parse_dir(p + 4, &err);
            if (!dir) {
                if (err == LR_REC_NOMEM) { rc = -1; break; }
                if (err == LR_REC_LONG)
                    fprintf(stderr, "metadata: dir vpath too long at line %d, skipping\n",
                            lineno);
                continue;
            }
            if (!metadata_vpath_ok(dir->vpath, 1) || record_taken(s, dir->vpath)) {
                fprintf(stderr, "metadata: line %d: dir record for '%s' %s; "
                                "skipped\n", lineno, dir->vpath,
                        metadata_vpath_ok(dir->vpath, 1)
                            ? "repeats a path already loaded"
                            : "is not a valid path");
                lr_dir_free(dir);
                continue;
            }
            state_insert_dir(s, dir);
            continue;
        }

        /* Symlink records: symlink|VPATH|TARGET|MTIME_SEC|MTIME_NSEC|UID|GID|INO */
        if (strncmp(p, "symlink|", 8) == 0) {
            int err;
            lr_symlink *sl = metadata_parse_symlink(p + 8, &err);
            if (!sl) {
                if (err == LR_REC_NOMEM) { rc = -1; break; }
                if (err == LR_REC_LONG)
                    fprintf(stderr,
                            "metadata: symlink vpath/target too long at line %d, skipping\n",
                            lineno);
                continue;
            }
            if (!metadata_vpath_ok(sl->vpath, 0) || record_taken(s, sl->vpath)) {
                fprintf(stderr, "metadata: line %d: symlink record for '%s' "
                                "%s; skipped\n", lineno, sl->vpath,
                        metadata_vpath_ok(sl->vpath, 0)
                            ? "repeats a path already loaded"
                            : "is not a valid path");
                lr_symlink_free(sl);
                continue;
            }
            state_insert_symlink(s, sl);
            continue;
        }

        /* Directories to remove from drives that are back: gone|DRIVE|VPATH */
        if (strncmp(p, "gone|", 5) == 0) {
            if (metadata_parse_gone(s, p + 5) != 0) { rc = -1; break; }
            continue;
        }

        /* File records:
         * file|DRIVE|VPATH|SIZE|POS_START|BLOCKS|MTIME_SEC|MTIME_NSEC|MODE|UID|GID|INO */
        if (strncmp(p, "file|", 5) != 0)
            continue;

        int   err;
        char  drive_name[64];
        lr_file *file = metadata_parse_file(s, p + 5, &err, drive_name);
        if (!file) {
            if (err == LR_REC_NOMEM) { rc = -1; break; }
            if (err == LR_REC_DRIVE) {
                /* Dropping the record would drop the file for good at the
                 * next save, while parity went on describing it.  Counted
                 * here and refused below. */
                if (unknown_files++ == 0)
                    snprintf(unknown_name, sizeof(unknown_name), "%s", drive_name);
            } else if (err == LR_REC_REAL) {
                /* The same, for a file that cannot be reached where its
                 * drive now is. */
                if (long_files++ == 0)
                    snprintf(long_name, sizeof(long_name), "%s", drive_name);
            } else if (err == LR_REC_LONG) {
                fprintf(stderr, "metadata: file vpath too long at line %d, skipping\n",
                        lineno);
            }
            continue;
        }

        /* A path the mount could not have made (joined to the drive's
         * directory it would name something outside it), or one already
         * loaded: the record is dropped, and parity at the positions it
         * held is recomputed, since it may still carry that file's data. */
        if (!metadata_vpath_ok(file->vpath, 0) || record_taken(s, file->vpath)) {
            fprintf(stderr, "metadata: line %d: file record for '%s' %s; "
                            "skipped\n", lineno, file->vpath,
                    metadata_vpath_ok(file->vpath, 0)
                        ? "repeats a path already loaded"
                        : "is not a valid path");
            int bad = file->block_count > 0 &&
                      (uint64_t)file->parity_pos_start + file->block_count <= UINT32_MAX &&
                      state_add_recover_dirty(s, file->parity_pos_start,
                                              file->block_count,
                                              LR_ALL_DRIVES) != 0;
            lr_file_free(file);
            if (bad) {
                rc = -1;
                break;
            }
            continue;
        }

        /* A block count that does not match the size, or a range that runs
         * past the last position, cannot be trusted: extending the stored
         * range would claim positions other files and the free list hold.
         * The file gets a range of its own once everything is loaded. */
        uint64_t expected = blocks_for_size64((uint64_t)file->size, file_block_size);
        if (file->size < 0 || expected > LR_MAX_FILE_BLOCKS) {
            fprintf(stderr, "metadata: %s: size %lld is more than a drive's "
                            "positions can cover; it has no parity\n",
                    file->vpath, (long long)file->size);
            file->block_count = 0;
        } else if (file->block_count != expected ||
                   (uint64_t)file->parity_pos_start + file->block_count > UINT32_MAX) {
            fprintf(stderr, "metadata: %s: stored positions (%u at %u) do not "
                            "match its size; it is given new ones\n",
                    file->vpath, file->block_count, file->parity_pos_start);
            if (nfix == capfix) {
                size_t nc = capfix ? capfix * 2 : 16;
                struct load_fix *g = realloc(fix, nc * sizeof(*g));
                if (!g) {
                    lr_file_free(file);
                    rc = -1;
                    break;
                }
                fix    = g;
                capfix = nc;
            }
            fix[nfix].f     = file;
            fix[nfix].start = file->parity_pos_start;
            fix[nfix].count = (uint64_t)file->parity_pos_start + file->block_count
                                  <= UINT32_MAX ? file->block_count : 0;
            fix[nfix].want  = (uint32_t)expected;
            nfix++;
            file->block_count = 0;
        }
        if (file->block_count == 0)
            file->parity_pos_start = 0;   /* meaningless with no blocks */

        /* Ensure this drive's allocator covers this file's position range.
         * A file with no blocks holds none (its start is meaningless). */
        uint32_t end = file->parity_pos_start + file->block_count;
        if (file->block_count > 0 &&
            end > s->drives[file->drive_idx].pos_alloc.next_free)
            s->drives[file->drive_idx].pos_alloc.next_free = end;

        state_insert_file(s, file);
    }

    /* The loop ends at the footer (copy_validate found one), or on an
     * error: getline gives -1 for both an end of file and a buffer it
     * could not allocate.  Records left unread must not pass for an array
     * without them. */
    if (nread == -1 && rc == 0) {
        fprintf(stderr, "metadata: reading '%s' stopped at line %d: %s\n",
                s->cfg.content_paths[content_idx], lineno + 1,
                errno ? strerror(errno) : "unexpected end");
        rc = -1;
    }

    free(line);
    fclose(f);
    for (i = 0; i < ncopies; i++)
        free(copies[i].buf);
    free(copies);

    if (rc == 0 && unknown_files > 0) {
        fprintf(stderr,
                "metadata: the content file holds %u file(s) on drive '%s', "
                "which is not in the config.  Refusing to start: they would "
                "be dropped from the array while parity still describes "
                "them.  Put the `data %s ...` line back (renaming a drive is "
                "not supported).  To give those files up, keep the line and "
                "delete them through the mount first.\n",
                unknown_files, unknown_name, unknown_name);
        rc = -1;
    }
    if (rc == 0 && long_files > 0) {
        unsigned li = 0;
        while (li + 1 < s->drive_count && strcmp(s->drives[li].name, long_name))
            li++;
        fprintf(stderr,
                "metadata: %u file(s) on drive '%s' would have a path longer "
                "than %d bytes in its directory %s.  Refusing to start: they "
                "could not be reached.  Give the drive a shorter directory.\n",
                long_files, long_name, PATH_MAX, s->drives[li].dir);
        rc = -1;
    }
    if (rc != 0) {
        free(fix);
        if (lineno > 0 && unknown_files == 0 && long_files == 0)
            fprintf(stderr, "metadata: failed to load '%s'\n",
                    s->cfg.content_paths[content_idx]);
        return -1;
    }

    /* Two files on one drive whose ranges overlap cannot both have their
     * data in parity there: the second (by position) joins the files below,
     * and its range is recomputed with the rest. */
    state_rebuild_pos_indexes(s);
    for (i = 0; i < s->drive_count && rc == 0; i++) {
        lr_pos_entry *idx = s->pos_index[i];
        uint32_t      cnt = s->pos_index_count[i];
        uint64_t      end = 0;
        for (uint32_t k = 0; k < cnt; k++) {
            uint64_t e = (uint64_t)idx[k].pos_start + idx[k].block_count;
            if (k > 0 && idx[k].pos_start < end) {
                lr_file *ff = idx[k].file;
                fprintf(stderr, "metadata: %s: its positions (%u at %u) "
                                "overlap another file's on drive '%s'; it is "
                                "given new ones\n", ff->vpath, ff->block_count,
                        ff->parity_pos_start, s->drives[i].name);
                if (nfix == capfix) {
                    size_t nc = capfix ? capfix * 2 : 16;
                    struct load_fix *g = realloc(fix, nc * sizeof(*g));
                    if (!g) {
                        rc = -1;
                        break;
                    }
                    fix    = g;
                    capfix = nc;
                }
                fix[nfix].f     = ff;
                fix[nfix].start = ff->parity_pos_start;
                fix[nfix].count = ff->block_count;
                fix[nfix].want  = ff->block_count;
                nfix++;
                ff->block_count      = 0;
                ff->parity_pos_start = 0;
            }
            if (e > end)
                end = e;
        }
    }

    /* The free positions are whatever no file holds below each drive's
     * high-water mark: worked out from the records, never read from the
     * file, so a free range can never overlap a file's.  Files whose
     * stored range was dropped (it did not match their size, or overlapped
     * another) then get a range of their own, and both ranges are dirty. */
    if (rc == 0)
        state_rebuild_allocators(s);
    for (size_t k = 0; k < nfix && rc == 0; k++)
        if (fix[k].count > 0 &&
            state_add_recover_dirty(s, fix[k].start, fix[k].count,
                                    LR_ALL_DRIVES) != 0)
            rc = -1;
    for (size_t k = 0; k < nfix && rc == 0; k++) {
        lr_file *ff = fix[k].f;
        uint32_t pos = alloc_positions(&s->drives[ff->drive_idx].pos_alloc,
                                       fix[k].want);
        if (pos == UINT32_MAX) {
            fprintf(stderr, "metadata: %s: no positions left; it has no "
                            "parity\n", ff->vpath);
            continue;
        }
        ff->parity_pos_start = pos;
        ff->block_count      = fix[k].want;
        if (state_add_recover_dirty(s, pos, fix[k].want, LR_ALL_DRIVES) != 0)
            rc = -1;
    }
    free(fix);
    if (rc != 0) {
        fprintf(stderr, "metadata: out of memory\n");
        return -1;
    }
    if (nfix > 0)
        state_rebuild_pos_indexes(s);

    /* Every record a number of its own. */
    int renum = state_check_inos(s);
    if (renum < 0) {
        fprintf(stderr, "metadata: out of memory\n");
        return -1;
    }
    if (renum > 0)
        fprintf(stderr, "metadata: %d record(s) had an inode number another "
                        "record has; they are given new ones\n", renum);

    /* A content file from before these headers existed says nothing about
     * parity: take the configured levels as they are. */
    if (!seen_levels)
        s->parity_known = s->cfg.parity_levels;
    if (!seen_valid)
        s->parity_valid = s->parity_known >= 32
                              ? 0xFFFFFFFFu : (1u << s->parity_known) - 1;
    s->content_loaded = 1;

    if (s->drive_order_changed)
        fprintf(stderr,
                "metadata: the order of the `data` lines has changed since "
                "parity was written (a line was removed, inserted or moved). "
                "Existing parity no longer matches and will be recomputed in "
                "full; nothing can be recovered from it until that is done.\n");

    return 0;
}

/* ------------------------------------------------------------------ */
/* Save                                                                */
/* ------------------------------------------------------------------ */

int metadata_fsync_parent_dir(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    int fd = open(dirname(tmp), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = fsync(fd);
    int err = errno;
    close(fd);
    errno = err;
    return rc;
}

/* Build the content file image for the current state.  Returns 0 and a
 * malloc'd buffer, or -1. */
static int build_content(lr_state *s, char **out_buf, size_t *out_len)
{
    char  *mbuf  = NULL;
    size_t msize = 0;
    FILE  *mf    = open_memstream(&mbuf, &msize);
    if (!mf) {
        fprintf(stderr, "metadata_save: open_memstream failed: %s\n",
                strerror(errno));
        return -1;
    }

    fprintf(mf, "# liveraid content\n");
    fprintf(mf, "# version: %d\n", META_VERSION);
    fprintf(mf, "# generation: %llu\n", (unsigned long long)s->generation);
    if (s->array_id[0])
        fprintf(mf, "# array_id: %s\n", s->array_id);
    fprintf(mf, "# blocksize: %u\n", s->cfg.block_size);
    fprintf(mf, "# parity_levels: %u\n", s->cfg.parity_levels);
    fputs("# parity_valid:", mf);
    {
        uint32_t valid = __atomic_load_n(&s->parity_valid, __ATOMIC_RELAXED);
        for (unsigned p = 0; p < s->cfg.parity_levels; p++)
            if (valid & (1u << p))
                fprintf(mf, " %u", p + 1);
    }
    fputc('\n', mf);
    for (unsigned d = 0; d < s->drive_count; d++) {
        lr_pos_allocator *pa = &s->drives[d].pos_alloc;
        /* The free positions are not written: the load works them out
         * from the records. */
        fprintf(mf, "# drive_next_free: %s %u\n", s->drives[d].name, pa->next_free);
    }
    fprintf(mf, "# next_ino: %llu\n", (unsigned long long)s->next_ino);
    /* Blocks may have changed unrecorded (state.h): until a repair, one
     * that does not match its checksum is taken as written. */
    if (__atomic_load_n(&s->sums_suspect, __ATOMIC_RELAXED))
        fprintf(mf, "# checksums: suspect\n");

    lr_list_node *node;
    for (node = lr_list_head(&s->file_list); node; node = node->next) {
        metadata_put_file(mf, s, (lr_file *)node->data);
        fputc('\n', mf);
    }
    for (node = lr_list_head(&s->dir_list); node; node = node->next) {
        metadata_put_dir(mf, (lr_dir *)node->data);
        fputc('\n', mf);
    }
    for (node = lr_list_head(&s->symlink_list); node; node = node->next) {
        metadata_put_symlink(mf, (lr_symlink *)node->data);
        fputc('\n', mf);
    }
    for (unsigned g = 0; g < s->gone_count; g++) {
        metadata_put_gone(mf, s, &s->gone[g]);
        fputc('\n', mf);
    }

    /* Flush to get msize, compute the CRC of the body, append the footer. */
    if (fflush(mf) != 0 || ferror(mf)) {
        fprintf(stderr, "metadata_save: out of memory building the content file\n");
        fclose(mf);
        free(mbuf);
        return -1;
    }
    uint32_t crc = crc32_update(0xFFFFFFFFU, (const uint8_t *)mbuf, msize)
                   ^ 0xFFFFFFFFU;
    fprintf(mf, "# crc32: %08X\n", crc);
    int bad = ferror(mf);
    if (fclose(mf) != 0 || bad) {   /* updates mbuf/msize to include the footer */
        fprintf(stderr, "metadata_save: out of memory building the content file\n");
        free(mbuf);
        return -1;
    }

    *out_buf = mbuf;
    *out_len = msize;
    return 0;
}

/*
 * Write the image to one content path: temp file, fsync, rename, fsync of
 * the directory.  The file already there is replaced only by a complete new
 * one: any failure on the way removes the temp file and leaves it alone.
 */
static int write_to_path(const char *path, const char *buf, size_t len)
{
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        fprintf(stderr, "metadata_save: cannot open '%s': %s\n",
                tmp, strerror(errno));
        return -1;
    }

    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, buf + done, len - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "metadata_save: write to '%s': %s\n",
                    tmp, strerror(errno));
            close(fd);
            unlink(tmp);
            return -1;
        }
        done += (size_t)n;
    }

    if (fsync(fd) != 0) {
        fprintf(stderr, "metadata_save: fsync of '%s': %s\n",
                tmp, strerror(errno));
        close(fd);
        unlink(tmp);
        return -1;
    }
    if (close(fd) != 0) {
        fprintf(stderr, "metadata_save: close of '%s': %s\n",
                tmp, strerror(errno));
        unlink(tmp);
        return -1;
    }

    if (rename(tmp, path) != 0) {
        fprintf(stderr, "metadata_save: rename '%s' -> '%s': %s\n",
                tmp, path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    metadata_fsync_parent_dir(path);

    return 0;
}

/* One save at a time: every save writes the same temp files, and the
 * generations must reach the disk in order. */
static pthread_mutex_t save_mutex = PTHREAD_MUTEX_INITIALIZER;

void metadata_save_lock(void)   { pthread_mutex_lock(&save_mutex); }
void metadata_save_unlock(void) { pthread_mutex_unlock(&save_mutex); }

int metadata_build(lr_state *s, char **buf, size_t *len)
{
    /* Each save is a new generation, so the loader can tell which copy is
     * the newest when some paths missed one. */
    s->generation++;
    if (build_content(s, buf, len) != 0) {
        s->generation--;
        return -1;
    }
    return 0;
}

int metadata_write(lr_state *s, const char *buf, size_t len)
{
    unsigned ok = 0;
    for (unsigned i = 0; i < s->cfg.content_count; i++) {
        if (write_to_path(s->cfg.content_paths[i], buf, len) == 0)
            ok++;
    }

    unsigned total = s->cfg.content_count;
    if (ok < total)
        fprintf(stderr, "metadata_save: %s: the content file was saved to %u "
                        "of %u path(s)\n",
                ok == 0 ? "ERROR" : "warning", ok, total);
    return ok == total ? 0 : (ok > 0 ? 1 : -1);
}

int metadata_save(lr_state *s)
{
    metadata_save_lock();
    char  *buf = NULL;
    size_t len = 0;
    pthread_rwlock_rdlock(&s->state_lock);
    int rc = metadata_build(s, &buf, &len);
    pthread_rwlock_unlock(&s->state_lock);
    if (rc == 0)
        rc = metadata_write(s, buf, len);
    free(buf);
    metadata_save_unlock();
    return rc;
}
