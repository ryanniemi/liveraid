#define _GNU_SOURCE
#include "sums.h"
#include "state.h"
#include "journal.h"

#include <isa-l/crc64.h>

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct lr_sums {
    unsigned count;
    int      readonly;              /* LR_SUMS_READ: entries are never written */
    int      fd[LR_DRIVE_MAX];
    int      off[LR_DRIVE_MAX];     /* atomic; the descriptor stays open */
    char    *path[LR_DRIVE_MAX];
};

uint64_t sums_of(const void *buf, size_t len)
{
    uint64_t c = crc64_ecma_refl(0, (const unsigned char *)buf, len);
    return c ? c : 1;
}

static void make_header(char *hdr, const lr_state *s, unsigned d)
{
    memset(hdr, 0, LR_SUMS_HDR);
    snprintf(hdr, LR_SUMS_HDR,
             "liveraid checksums\nversion: 1\narray: %s\ndrive: %s\n"
             "blocksize: %u\n", s->array_id, s->drives[d].name,
             s->cfg.block_size);
}

static int write_all_at(int fd, const void *buf, size_t len, off_t off)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, (const char *)buf + done, len - done,
                           off + (off_t)done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

/* Open drive d's file, emptying it on LR_SUMS_RESET or if it is not this
 * drive's of this array (LR_SUMS_READ: refusing it instead).  Returns the
 * descriptor, or -1 (errno set). */
static int open_one(lr_state *s, unsigned d, const char *path, int how)
{
    int reset = how == LR_SUMS_RESET;
    int fd = how == LR_SUMS_READ ? open(path, O_RDONLY | O_CLOEXEC)
                                 : open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;

    char want[LR_SUMS_HDR], have[LR_SUMS_HDR];
    make_header(want, s, d);
    struct stat st;
    if (fstat(fd, &st) != 0)
        goto fail;
    int ok = st.st_size >= LR_SUMS_HDR &&
             pread(fd, have, LR_SUMS_HDR, 0) == LR_SUMS_HDR &&
             memcmp(have, want, LR_SUMS_HDR) == 0;
    if (ok && !reset)
        return fd;
    if (how == LR_SUMS_READ) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    if (!ok && st.st_size > LR_SUMS_HDR)
        fprintf(stderr, "sums: '%s' holds the checksums of another array, "
                        "drive or block size; drive '%s' starts with none\n",
                path, s->drives[d].name);
    if (ftruncate(fd, 0) != 0 || write_all_at(fd, want, LR_SUMS_HDR, 0) != 0 ||
        fsync(fd) != 0)
        goto fail;
    return fd;
fail:
    {
        int e = errno;
        close(fd);
        errno = e;
    }
    return -1;
}

int sums_open(lr_state *s, int how)
{
    s->sums = NULL;
    if (s->cfg.content_count == 0 || s->drive_count == 0)
        return 0;
    struct lr_sums *u = calloc(1, sizeof(*u));
    if (!u)
        return -1;
    u->count    = s->drive_count;
    u->readonly = how == LR_SUMS_READ;
    for (unsigned d = 0; d < u->count; d++) {
        u->fd[d] = -1;
        u->off[d] = 1;
        size_t n = strlen(s->cfg.content_paths[0]) + 16;
        if (!(u->path[d] = malloc(n))) {
            for (unsigned k = 0; k < d; k++) {
                if (u->fd[k] >= 0)
                    close(u->fd[k]);
                free(u->path[k]);
            }
            free(u);
            return -1;
        }
        snprintf(u->path[d], n, "%s.sums.%u", s->cfg.content_paths[0], d + 1);
        u->fd[d] = open_one(s, d, u->path[d], how);
        if (u->fd[d] < 0 && how != LR_SUMS_READ)
            fprintf(stderr, "sums: WARNING: cannot use '%s' (%s); drive '%s' "
                            "has no block checksums\n", u->path[d],
                    strerror(errno), s->drives[d].name);
        else if (u->fd[d] >= 0)
            u->off[d] = 0;
    }
    s->sums = u;
    return 0;
}

void sums_close(lr_state *s)
{
    struct lr_sums *u = s->sums;
    if (!u)
        return;
    for (unsigned d = 0; d < u->count; d++) {
        if (u->fd[d] >= 0)
            close(u->fd[d]);
        free(u->path[d]);
    }
    free(u);
    s->sums = NULL;
}

int sums_on(lr_state *s, unsigned d)
{
    struct lr_sums *u = s->sums;
    return u && d < u->count && !__atomic_load_n(&u->off[d], __ATOMIC_RELAXED);
}

/*
 * Turn drive d's checksums off: a write to its file failed, so entries
 * there may no longer describe the blocks.  The file is removed, so that
 * the next mount starts with none rather than trust them; if it cannot be,
 * no checksum is trusted to tell damage from change until a repair (state.h).
 */
static void turn_off(lr_state *s, unsigned d, const char *what, int err)
{
    struct lr_sums *u = s->sums;
    if (__atomic_exchange_n(&u->off[d], 1, __ATOMIC_RELAXED))
        return;
    fprintf(stderr, "sums: WARNING: %s '%s' failed (%s); drive '%s' has no "
                    "block checksums until the next mount\n", what,
            u->path[d], strerror(err), s->drives[d].name);
    if (unlink(u->path[d]) != 0 && errno != ENOENT) {
        fprintf(stderr, "sums: cannot remove '%s' (%s); until a repair, a "
                        "block that does not match its checksum is taken as "
                        "changed, not damaged\n", u->path[d], strerror(errno));
        __atomic_store_n(&s->sums_suspect, 1, __ATOMIC_RELAXED);
        if (s->journal)
            journal_request_checkpoint(s->journal);
    }
}

uint64_t sums_get(lr_state *s, unsigned d, uint32_t pos)
{
    if (!sums_on(s, d))
        return 0;
    uint64_t v = 0;
    off_t at = LR_SUMS_HDR + (off_t)pos * 8;
    ssize_t n;
    do
        n = pread(s->sums->fd[d], &v, sizeof(v), at);
    while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof(v))
        return 0;       /* past the end: never written */
    return le64toh(v);
}

void sums_put(lr_state *s, unsigned d, uint32_t pos, uint64_t v)
{
    if (!sums_on(s, d) || s->sums->readonly)
        return;
    uint64_t le = htole64(v);
    if (write_all_at(s->sums->fd[d], &le, sizeof(le),
                     LR_SUMS_HDR + (off_t)pos * 8) != 0)
        turn_off(s, d, "writing to", errno);
}

void sums_sync(lr_state *s)
{
    struct lr_sums *u = s->sums;
    for (unsigned d = 0; u && !u->readonly && d < u->count; d++)
        if (sums_on(s, d) && fdatasync(u->fd[d]) != 0)
            turn_off(s, d, "syncing", errno);
}

const char *sums_state_word(lr_state *s)
{
    struct lr_sums *u = s->sums;
    if (!u)
        return "off";
    unsigned off = 0;
    for (unsigned d = 0; d < u->count; d++)
        off += sums_on(s, d) ? 0 : 1;
    if (off == u->count)
        return "off";
    if (__atomic_load_n(&s->sums_suspect, __ATOMIC_RELAXED))
        return "suspect";
    return off ? "partial" : "on";
}
