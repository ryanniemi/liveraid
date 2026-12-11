#define _GNU_SOURCE
#include "dcall.h"
#include "state.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/xattr.h>
#include <unistd.h>

#define DC_MAX_THREADS 8        /* per drive */
#define DC_IDLE_EXIT_S 60       /* an idle thread beyond the first exits */
/* Handing a call to a thread and back costs two wake-ups, more than most
 * calls into a drive take.  So a caller first polls for its result, and a
 * thread that finished a call polls for the next one, for this long before
 * sleeping (not on a machine with one CPU, where polling would only delay
 * the thread it waits for). */
#define DC_SPIN_CALLER_NS  30000
#define DC_SPIN_WORKER_NS 100000

enum {
    DC_OPEN, DC_CLOSE, DC_MKDIR, DC_RMDIR, DC_UNLINK, DC_RENAME, DC_LSTAT,
    DC_FSTAT, DC_CHMOD, DC_FCHMOD, DC_LCHOWN, DC_FCHOWN, DC_UTIMENS,
    DC_TRUNCATE, DC_FTRUNCATE, DC_LSETXATTR, DC_LREMOVEXATTR, DC_LGETXATTR,
    DC_LLISTXATTR, DC_READ_BLOCK, DC_DIR_HAS_ENTRIES, DC_STATVFS, DC_READLINK,
    DC_LIST_DIR, DC_FSYNC, DC_STAT
};

static const char *const op_name[] = {
    "open", "close", "mkdir", "rmdir", "unlink", "rename", "lstat", "fstat",
    "chmod", "fchmod", "chown", "fchown", "utimens", "truncate", "ftruncate",
    "setxattr", "removexattr", "getxattr", "listxattr", "read", "readdir",
    "statvfs", "readlink", "listing", "fsync", "stat",
};

enum { DC_QUEUED, DC_RUNNING, DC_DONE };

typedef struct lr_dcall lr_dcall;
struct lr_dcall {
    lr_dcall       *next;
    int             op;
    char           *path, *path2, *name;
    void           *buf;        /* setxattr's value; getxattr's, listxattr's
                                 * and read's result */
    size_t          len;        /* bytes in buf */
    size_t          want;       /* read: bytes the record covers */
    int             fd, flags;
    mode_t          mode;
    uid_t           uid;
    gid_t           gid;
    off_t           off;
    struct timespec ts[2];
    struct stat     st;
    struct statvfs  sv;
    long            ret;
    int             err;
    unsigned        state;      /* DC_*; DC_DONE stored with release */
    int             abandoned;  /* its caller gave up waiting */
    time_t          started;
};

typedef struct lr_dpool {
    pthread_mutex_t lock;
    pthread_cond_t  work;       /* a call is queued, or stop */
    pthread_cond_t  done;       /* a call finished, or a thread exited */
    lr_dcall       *head, *tail;
    unsigned        threads;    /* alive */
    unsigned        idle;       /* waiting for work */
    unsigned        spinning;   /* polling for work (see DC_SPIN_*) */
    unsigned        queued;     /* calls in the queue (read while polling) */
    unsigned        late;       /* running calls whose callers gave up */
    int             stop;
    lr_state       *s;
    unsigned        d;
} lr_dpool;

static int g_spin;      /* poll at all: more than one CPU (set by dcall_init) */

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static inline void cpu_relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

/* Poll *v until it is nonzero (want 0) or equals want, for at most ns. */
static int spin_until(const unsigned *v, unsigned want, uint64_t ns)
{
    if (!g_spin)
        return 0;
    uint64_t end = mono_ns() + ns;
    for (;;) {
        for (int i = 0; i < 64; i++) {
            unsigned x = __atomic_load_n(v, __ATOMIC_ACQUIRE);
            if (want ? x == want : x != 0)
                return 1;
            cpu_relax();
        }
        if (mono_ns() >= end)
            return 0;
    }
}

/* ------------------------------------------------------------------ */
/* The calls themselves                                                 */
/* ------------------------------------------------------------------ */

/* Read want bytes at offset into buf (bs bytes, zero padded); see
 * dc_read_block.  0 or -1. */
static int read_block_into(const char *path, off_t offset, size_t want,
                           void *buf, size_t bs)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;

    /* A block that is all hole is zeros: no need to read it. */
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size >= offset + (off_t)want) {
        off_t data = lseek(fd, offset, SEEK_DATA);
        if ((data < 0 && errno == ENXIO) ||
            (data >= 0 && data >= offset + (off_t)want)) {
            close(fd);
            memset(buf, 0, bs);
            return 0;
        }
    }

    size_t done = 0;
    while (done < want) {
        ssize_t n = pread(fd, (char *)buf + done, want - done,
                          offset + (off_t)done);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break;
    }
    int saved = errno;
    close(fd);
    if (done < want) {
        errno = saved ? saved : EIO;
        return -1;
    }
    if (want < bs)
        memset((char *)buf + want, 0, bs - want);
    return 0;
}

/* 1 if the directory holds anything but . and .., 0 if not, -1 if it
 * cannot be read. */
static int dir_has_entries_at(const char *path)
{
    DIR *dp = opendir(path);
    if (!dp)
        return -1;
    struct dirent *de;
    int found = 0;
    while (!found && (de = readdir(dp)) != NULL)
        found = strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0;
    closedir(dp);
    return found;
}

/* The entries of the directory at path but . and .., as records of a
 * d_type byte followed by the name and its NUL, in a malloc'd buffer
 * (*out, *len bytes).  0, or -1 when it cannot be opened or read. */
static int list_dir_at(const char *path, char **out, size_t *len)
{
    DIR *dp = opendir(path);
    if (!dp)
        return -1;
    size_t cap = 4096, n = 0;
    char  *buf = malloc(cap);
    int    err = buf ? 0 : ENOMEM;
    while (!err) {
        errno = 0;
        struct dirent *de = readdir(dp);
        if (!de) {
            err = errno;
            break;
        }
        const char *nm = de->d_name;
        if (nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0')))
            continue;
        size_t l = strlen(nm) + 2;
        if (n + l > cap) {
            char *grown = realloc(buf, cap * 2 + l);
            if (!grown) {
                err = ENOMEM;
                break;
            }
            buf = grown;
            cap = cap * 2 + l;
        }
        buf[n] = (char)de->d_type;
        memcpy(buf + n + 1, nm, l - 1);
        n += l;
    }
    closedir(dp);
    if (err) {
        free(buf);
        errno = err;
        return -1;
    }
    *out = buf;
    *len = n;
    return 0;
}

static void exec(lr_dcall *c)
{
    long r = -1;
    errno = 0;
    switch (c->op) {
    case DC_OPEN:      r = open(c->path, c->flags, c->mode);              break;
    case DC_CLOSE:     r = close(c->fd);                                  break;
    case DC_MKDIR:     r = mkdir(c->path, c->mode);                       break;
    case DC_RMDIR:     r = rmdir(c->path);                                break;
    case DC_UNLINK:    r = unlink(c->path);                               break;
    case DC_RENAME:    r = rename(c->path, c->path2);                     break;
    case DC_LSTAT:     r = lstat(c->path, &c->st);                        break;
    case DC_FSTAT:     r = fstat(c->fd, &c->st);                          break;
    case DC_CHMOD:     r = chmod(c->path, c->mode);                       break;
    case DC_FCHMOD:    r = fchmod(c->fd, c->mode);                        break;
    case DC_LCHOWN:    r = lchown(c->path, c->uid, c->gid);               break;
    case DC_FCHOWN:    r = fchown(c->fd, c->uid, c->gid);                 break;
    case DC_UTIMENS:   r = utimensat(AT_FDCWD, c->path, c->ts, 0);        break;
    case DC_TRUNCATE:  r = truncate(c->path, c->off);                     break;
    case DC_FTRUNCATE: r = ftruncate(c->fd, c->off);                      break;
    case DC_LSETXATTR:
        r = lsetxattr(c->path, c->name, c->buf, c->len, c->flags);
        break;
    case DC_LREMOVEXATTR: r = lremovexattr(c->path, c->name);             break;
    case DC_LGETXATTR:
        r = lgetxattr(c->path, c->name, c->buf, c->len);
        break;
    case DC_LLISTXATTR: r = llistxattr(c->path, c->buf, c->len);          break;
    case DC_READ_BLOCK:
        r = read_block_into(c->path, c->off, c->want, c->buf, c->len);
        break;
    case DC_DIR_HAS_ENTRIES: r = dir_has_entries_at(c->path);             break;
    case DC_STATVFS:   r = statvfs(c->path, &c->sv);                      break;
    case DC_READLINK:  r = readlink(c->path, c->buf, c->len);             break;
    case DC_LIST_DIR: {
        char  *b = NULL;
        size_t l = 0;
        r = list_dir_at(c->path, &b, &l);
        if (r == 0) {
            c->buf = b;
            c->len = l;
        }
        break;
    }
    case DC_FSYNC:     r = fsync(c->fd);                                  break;
    case DC_STAT:      r = stat(c->path, &c->st);                         break;
    }
    c->ret = r;
    c->err = r < 0 ? (errno ? errno : EIO) : 0;
}

/* A call that finished after its caller gave up: put back what it changed,
 * where that can be done, and say what happened. */
static void undo_late(lr_state *s, unsigned d, lr_dcall *c)
{
    const char *what = "it changed nothing";
    if (c->ret >= 0) {
        switch (c->op) {
        case DC_OPEN:
            close((int)c->ret);
            if ((c->flags & O_CREAT) && (c->flags & O_EXCL)) {
                unlink(c->path);
                what = "the file it created was removed";
            } else if (c->flags & O_TRUNC) {
                what = "it truncated the file, which is not recorded: the "
                       "rest is read through parity";
            } else {
                what = "closed";
            }
            break;
        case DC_MKDIR:
            rmdir(c->path);
            what = "the directory it made was removed";
            break;
        case DC_RENAME:
            what = rename(c->path2, c->path) == 0 ? "undone"
                                                  : "it could not be undone";
            break;
        case DC_RMDIR: case DC_UNLINK:
            what = "it stands";
            break;
        case DC_CHMOD: case DC_FCHMOD: case DC_LCHOWN: case DC_FCHOWN:
        case DC_UTIMENS: case DC_LSETXATTR: case DC_LREMOVEXATTR:
            what = "it stands on the drive; the record was not changed";
            break;
        case DC_TRUNCATE: case DC_FTRUNCATE:
            what = "it stands on the drive and is not recorded";
            break;
        default:
            break;
        }
    } else {
        what = "it failed";
    }
    fprintf(stderr, "liveraid: drive '%s': the %s of %s that timed out "
                    "finished %ld s after it started; %s\n",
            s->drives[d].name, op_name[c->op], c->path ? c->path : "a file",
            (long)(time(NULL) - c->started), what);
}

static void free_call(lr_dcall *c)
{
    if (!c)
        return;
    free(c->path);
    free(c->path2);
    free(c->name);
    free(c->buf);
    free(c);
}

/* ------------------------------------------------------------------ */
/* Pools                                                                */
/* ------------------------------------------------------------------ */

static void *worker(void *arg)
{
    lr_dpool *p = arg;
    lr_state *s = p->s;
    unsigned  d = p->d;

    pthread_mutex_lock(&p->lock);
    for (;;) {
        if (!p->head && !p->stop && g_spin) {
            p->spinning++;
            pthread_mutex_unlock(&p->lock);
            spin_until(&p->queued, 0, DC_SPIN_WORKER_NS);
            pthread_mutex_lock(&p->lock);
            p->spinning--;
        }
        while (!p->head && !p->stop) {
            struct timespec dl;
            clock_gettime(CLOCK_MONOTONIC, &dl);
            dl.tv_sec += DC_IDLE_EXIT_S;
            p->idle++;
            int rc = pthread_cond_timedwait(&p->work, &p->lock, &dl);
            p->idle--;
            if (rc == ETIMEDOUT && !p->head && p->threads > 1)
                goto out;
        }
        if (!p->head)
            break;                  /* stopping, nothing left */

        lr_dcall *c = p->head;
        p->head = c->next;
        if (!p->head)
            p->tail = NULL;
        __atomic_store_n(&p->queued, p->queued - 1, __ATOMIC_RELAXED);
        __atomic_store_n(&c->state, DC_RUNNING, __ATOMIC_RELAXED);
        c->started = time(NULL);
        pthread_mutex_unlock(&p->lock);

        exec(c);

        pthread_mutex_lock(&p->lock);
        /* A caller may be polling c->state without the lock: once it reads
         * DC_DONE it frees c, so nothing here touches c after that store.
         * An abandoned call is this thread's to free. */
        int late = c->abandoned;
        if (late)
            p->late--;
        else
            __atomic_store_n(&c->state, DC_DONE, __ATOMIC_RELEASE);
        /* The drive has answered, and nothing else is stuck in it. */
        int back = p->late == 0 &&
                   __atomic_exchange_n(&s->drives[d].hung, 0, __ATOMIC_ACQ_REL);
        pthread_cond_broadcast(&p->done);
        pthread_mutex_unlock(&p->lock);

        if (late) {
            undo_late(s, d, c);
            free_call(c);
        }
        if (back) {
            fprintf(stderr, "liveraid: drive '%s' answers again and is used "
                            "again\n", s->drives[d].name);
            __atomic_store_n(&s->drive_answered, 1, __ATOMIC_RELEASE);
        }
        pthread_mutex_lock(&p->lock);
    }
out:
    p->threads--;
    pthread_cond_broadcast(&p->done);
    pthread_mutex_unlock(&p->lock);
    return NULL;
}

int dcall_init(lr_state *s)
{
    for (unsigned d = 0; d < s->drive_count; d++) {
        lr_dpool *p = calloc(1, sizeof(*p));
        if (!p)
            return -1;
        pthread_condattr_t ca;
        pthread_condattr_init(&ca);
        pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
        pthread_mutex_init(&p->lock, NULL);
        pthread_cond_init(&p->work, &ca);
        pthread_cond_init(&p->done, &ca);
        pthread_condattr_destroy(&ca);
        p->s = s;
        p->d = d;
        s->drives[d].pool = p;
    }
    g_spin = get_nprocs() > 1;
    return 0;
}

void dcall_done(lr_state *s)
{
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += 2;
    for (unsigned d = 0; d < s->drive_count; d++) {
        lr_dpool *p = s->drives[d].pool;
        if (!p)
            continue;
        s->drives[d].pool = NULL;   /* later calls are made in place */
        pthread_mutex_lock(&p->lock);
        p->stop = 1;
        pthread_cond_broadcast(&p->work);
        while (p->threads > 0 &&
               pthread_cond_timedwait(&p->done, &p->lock, &dl) != ETIMEDOUT)
            ;
        unsigned left = p->threads;
        pthread_mutex_unlock(&p->lock);
        if (left == 0) {
            pthread_mutex_destroy(&p->lock);
            pthread_cond_destroy(&p->work);
            pthread_cond_destroy(&p->done);
            free(p);
        }
        /* else: a thread is still in the drive; it and the pool stay. */
    }
}

/* Mark drive d hung, saying so the first time. */
/* Under the pool's lock, with a late call in the drive: whatever clears
 * the flag (the last late call finishing) is then still to come. */
static void mark_hung(lr_state *s, unsigned d, const lr_dcall *c)
{
    if (__atomic_exchange_n(&s->drives[d].hung, 1, __ATOMIC_ACQ_REL))
        return;
    fprintf(stderr, "liveraid: WARNING: drive '%s' did not finish the %s of %s "
                    "within %u s (drive_timeout).  It is treated as missing "
                    "until it does: its files are read through parity, and "
                    "nothing on it can be changed.\n",
            s->drives[d].name, op_name[c->op], c->path ? c->path : "a file",
            s->cfg.drive_timeout_s);
}

/* Make the call: in place when there is no pool or no time limit, else on
 * the drive's pool, waiting at most the limit.  Returns 1 when it finished
 * (c->ret and c->err hold the result; c is the caller's to free), or 0 when
 * the caller has given up on it (the pool frees it; errno is EIO). */
static int run(lr_state *s, unsigned d, lr_dcall *c)
{
    lr_dpool *p = d < s->drive_count ? s->drives[d].pool : NULL;
    unsigned  t = s->cfg.drive_timeout_s;

    if (!p || t == 0) {
        exec(c);
        return 1;
    }
    if (__atomic_load_n(&s->drives[d].hung, __ATOMIC_ACQUIRE)) {
        c->ret = -1;
        c->err = EIO;
        return 1;
    }

    pthread_mutex_lock(&p->lock);
    if (p->stop) {
        pthread_mutex_unlock(&p->lock);
        exec(c);
        return 1;
    }
    __atomic_store_n(&c->state, DC_QUEUED, __ATOMIC_RELAXED);
    c->next  = NULL;
    if (p->tail)
        p->tail->next = c;
    else
        p->head = c;
    p->tail = c;
    __atomic_store_n(&p->queued, p->queued + 1, __ATOMIC_RELEASE);
    if (p->spinning > 0)
        ;                       /* a polling thread takes it */
    else if (p->idle == 0 && p->threads < DC_MAX_THREADS) {
        pthread_t th;
        if (lr_thread_create(&th, worker, p) == 0) {
            pthread_detach(th);
            p->threads++;
        } else if (p->threads == 0) {
            /* No thread at all: made in place. */
            p->head = p->tail = NULL;
            p->queued = 0;
            pthread_mutex_unlock(&p->lock);
            exec(c);
            return 1;
        }
    }
    if (p->spinning == 0)
        pthread_cond_signal(&p->work);

    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += t;
    pthread_mutex_unlock(&p->lock);
    if (spin_until(&c->state, DC_DONE, DC_SPIN_CALLER_NS))
        return 1;
    pthread_mutex_lock(&p->lock);
    for (;;) {
        while (c->state != DC_DONE)
            if (pthread_cond_timedwait(&p->done, &p->lock, &dl) == ETIMEDOUT)
                break;
        if (c->state == DC_DONE) {
            pthread_mutex_unlock(&p->lock);
            return 1;
        }
        /* Still queued with nothing stuck in the drive: a thread finished
         * just now and is about to take it. */
        if (c->state == DC_QUEUED && p->late == 0) {
            clock_gettime(CLOCK_MONOTONIC, &dl);
            dl.tv_sec += 1;
            continue;
        }
        break;
    }

    if (c->state == DC_QUEUED) {
        /* Every thread is stuck in the drive: taken off the queue. */
        lr_dcall **pp = &p->head, *prev = NULL;
        while (*pp && *pp != c) {
            prev = *pp;
            pp = &(*pp)->next;
        }
        if (*pp) {
            *pp = c->next;
            if (p->tail == c)
                p->tail = prev;
            __atomic_store_n(&p->queued, p->queued - 1, __ATOMIC_RELAXED);
        }
        mark_hung(s, d, c);
        pthread_mutex_unlock(&p->lock);
        c->ret = -1;
        c->err = EIO;
        return 1;
    }
    c->abandoned = 1;
    p->late++;
    mark_hung(s, d, c);     /* before unlocking: then the worker may free c */
    pthread_mutex_unlock(&p->lock);
    errno = EIO;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Wrappers                                                             */
/* ------------------------------------------------------------------ */

/* Made in place: no pool, or no time limit. */
static int direct(lr_state *s, unsigned d)
{
    return s->cfg.drive_timeout_s == 0 || d >= s->drive_count ||
           !s->drives[d].pool;
}

static lr_dcall *new_call(int op, const char *path, const char *path2)
{
    lr_dcall *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->op = op;
    c->fd = -1;
    if ((path && !(c->path = strdup(path))) ||
        (path2 && !(c->path2 = strdup(path2)))) {
        free_call(c);
        return NULL;
    }
    return c;
}

/* Run c and return its result as the system call would (errno set). */
static long finish(lr_state *s, unsigned d, lr_dcall *c)
{
    if (!c) {
        errno = ENOMEM;
        return -1;
    }
    if (!run(s, d, c))
        return -1;
    long r = c->ret;
    int  e = c->err;
    free_call(c);
    if (r < 0)
        errno = e;
    return r;
}

int dc_open(lr_state *s, unsigned d, const char *path, int flags, mode_t mode)
{
    if (direct(s, d))
        return open(path, flags, mode);
    lr_dcall *c = new_call(DC_OPEN, path, NULL);
    if (c) {
        c->flags = flags;
        c->mode  = mode;
    }
    return (int)finish(s, d, c);
}

int dc_close(lr_state *s, unsigned d, int fd)
{
    if (direct(s, d))
        return close(fd);
    lr_dcall *c = new_call(DC_CLOSE, NULL, NULL);
    if (!c)
        return close(fd);
    c->fd = fd;
    return (int)finish(s, d, c);
}

int dc_mkdir(lr_state *s, unsigned d, const char *path, mode_t mode)
{
    if (direct(s, d))
        return mkdir(path, mode);
    lr_dcall *c = new_call(DC_MKDIR, path, NULL);
    if (c)
        c->mode = mode;
    return (int)finish(s, d, c);
}

int dc_rmdir(lr_state *s, unsigned d, const char *path)
{
    if (direct(s, d))
        return rmdir(path);
    return (int)finish(s, d, new_call(DC_RMDIR, path, NULL));
}

int dc_unlink(lr_state *s, unsigned d, const char *path)
{
    if (direct(s, d))
        return unlink(path);
    return (int)finish(s, d, new_call(DC_UNLINK, path, NULL));
}

int dc_rename(lr_state *s, unsigned d, const char *from, const char *to)
{
    if (direct(s, d))
        return rename(from, to);
    return (int)finish(s, d, new_call(DC_RENAME, from, to));
}

/* A call that fills c->st: copied out before c is freed. */
static int stat_call(lr_state *s, unsigned d, lr_dcall *c, struct stat *st)
{
    if (!c) {
        errno = ENOMEM;
        return -1;
    }
    if (!run(s, d, c))
        return -1;
    int r = (int)c->ret, e = c->err;
    if (r == 0)
        *st = c->st;
    free_call(c);
    if (r < 0)
        errno = e;
    return r;
}

int dc_lstat(lr_state *s, unsigned d, const char *path, struct stat *st)
{
    if (direct(s, d))
        return lstat(path, st);
    return stat_call(s, d, new_call(DC_LSTAT, path, NULL), st);
}

int dc_fstat(lr_state *s, unsigned d, int fd, struct stat *st)
{
    if (direct(s, d))
        return fstat(fd, st);
    lr_dcall *c = new_call(DC_FSTAT, NULL, NULL);
    if (c)
        c->fd = fd;
    return stat_call(s, d, c, st);
}

int dc_chmod(lr_state *s, unsigned d, const char *path, mode_t mode)
{
    if (direct(s, d))
        return chmod(path, mode);
    lr_dcall *c = new_call(DC_CHMOD, path, NULL);
    if (c)
        c->mode = mode;
    return (int)finish(s, d, c);
}

int dc_fchmod(lr_state *s, unsigned d, int fd, mode_t mode)
{
    if (direct(s, d))
        return fchmod(fd, mode);
    lr_dcall *c = new_call(DC_FCHMOD, NULL, NULL);
    if (c) {
        c->fd   = fd;
        c->mode = mode;
    }
    return (int)finish(s, d, c);
}

int dc_lchown(lr_state *s, unsigned d, const char *path, uid_t uid, gid_t gid)
{
    if (direct(s, d))
        return lchown(path, uid, gid);
    lr_dcall *c = new_call(DC_LCHOWN, path, NULL);
    if (c) {
        c->uid = uid;
        c->gid = gid;
    }
    return (int)finish(s, d, c);
}

int dc_fchown(lr_state *s, unsigned d, int fd, uid_t uid, gid_t gid)
{
    if (direct(s, d))
        return fchown(fd, uid, gid);
    lr_dcall *c = new_call(DC_FCHOWN, NULL, NULL);
    if (c) {
        c->fd  = fd;
        c->uid = uid;
        c->gid = gid;
    }
    return (int)finish(s, d, c);
}

int dc_utimens(lr_state *s, unsigned d, const char *path,
               const struct timespec ts[2])
{
    if (direct(s, d))
        return utimensat(AT_FDCWD, path, ts, 0);
    lr_dcall *c = new_call(DC_UTIMENS, path, NULL);
    if (c) {
        c->ts[0] = ts[0];
        c->ts[1] = ts[1];
    }
    return (int)finish(s, d, c);
}

int dc_truncate(lr_state *s, unsigned d, const char *path, off_t size)
{
    if (direct(s, d))
        return truncate(path, size);
    lr_dcall *c = new_call(DC_TRUNCATE, path, NULL);
    if (c)
        c->off = size;
    return (int)finish(s, d, c);
}

int dc_ftruncate(lr_state *s, unsigned d, int fd, off_t size)
{
    if (direct(s, d))
        return ftruncate(fd, size);
    lr_dcall *c = new_call(DC_FTRUNCATE, NULL, NULL);
    if (c) {
        c->fd  = fd;
        c->off = size;
    }
    return (int)finish(s, d, c);
}

int dc_lsetxattr(lr_state *s, unsigned d, const char *path, const char *name,
                 const void *value, size_t size, int flags)
{
    if (direct(s, d))
        return lsetxattr(path, name, value, size, flags);
    lr_dcall *c = new_call(DC_LSETXATTR, path, NULL);
    if (c && (!(c->name = strdup(name)) ||
              (size && !(c->buf = malloc(size))))) {
        free_call(c);
        c = NULL;
    }
    if (c) {
        if (size)
            memcpy(c->buf, value, size);
        c->len   = size;
        c->flags = flags;
    }
    return (int)finish(s, d, c);
}

int dc_lremovexattr(lr_state *s, unsigned d, const char *path, const char *name)
{
    if (direct(s, d))
        return lremovexattr(path, name);
    lr_dcall *c = new_call(DC_LREMOVEXATTR, path, NULL);
    if (c && !(c->name = strdup(name))) {
        free_call(c);
        c = NULL;
    }
    return (int)finish(s, d, c);
}

/* A call that fills c->buf (len bytes): copied out to out before c is
 * freed.  Returns the call's result. */
static ssize_t buf_call(lr_state *s, unsigned d, lr_dcall *c, void *out,
                        size_t len)
{
    if (c && len && !(c->buf = malloc(len))) {
        free_call(c);
        c = NULL;
    }
    if (!c) {
        errno = ENOMEM;
        return -1;
    }
    c->len = len;
    if (!run(s, d, c))
        return -1;
    ssize_t r = c->ret;
    int     e = c->err;
    if (r > 0 && out)
        memcpy(out, c->buf, (size_t)r <= len ? (size_t)r : len);
    free_call(c);
    if (r < 0)
        errno = e;
    return r;
}

ssize_t dc_lgetxattr(lr_state *s, unsigned d, const char *path,
                     const char *name, void *value, size_t size)
{
    if (direct(s, d))
        return lgetxattr(path, name, value, size);
    lr_dcall *c = new_call(DC_LGETXATTR, path, NULL);
    if (c && !(c->name = strdup(name))) {
        free_call(c);
        c = NULL;
    }
    return buf_call(s, d, c, value, size);
}

ssize_t dc_llistxattr(lr_state *s, unsigned d, const char *path, char *list,
                      size_t size)
{
    if (direct(s, d))
        return llistxattr(path, list, size);
    return buf_call(s, d, new_call(DC_LLISTXATTR, path, NULL), list, size);
}

int dc_read_block(lr_state *s, unsigned d, const char *path, off_t offset,
                  size_t want, void *buf, size_t block_size)
{
    if (direct(s, d))
        return read_block_into(path, offset, want, buf, block_size);
    lr_dcall *c = new_call(DC_READ_BLOCK, path, NULL);
    if (c && !(c->buf = malloc(block_size))) {
        free_call(c);
        c = NULL;
    }
    if (!c) {
        errno = ENOMEM;
        return -1;
    }
    c->off  = offset;
    c->want = want;
    c->len  = block_size;
    if (!run(s, d, c))
        return -1;
    int r = (int)c->ret, e = c->err;
    if (r == 0)
        memcpy(buf, c->buf, block_size);
    free_call(c);
    if (r < 0)
        errno = e;
    return r;
}

int dc_dir_has_entries(lr_state *s, unsigned d, const char *path)
{
    if (direct(s, d))
        return dir_has_entries_at(path);
    return (int)finish(s, d, new_call(DC_DIR_HAS_ENTRIES, path, NULL));
}

int dc_list_dir(lr_state *s, unsigned d, const char *path, char **out,
                size_t *len)
{
    if (direct(s, d))
        return list_dir_at(path, out, len);
    lr_dcall *c = new_call(DC_LIST_DIR, path, NULL);
    if (!c) {
        errno = ENOMEM;
        return -1;
    }
    if (!run(s, d, c))
        return -1;
    int r = (int)c->ret, e = c->err;
    if (r == 0) {
        *out = c->buf;
        *len = c->len;
        c->buf = NULL;
    }
    free_call(c);
    if (r < 0)
        errno = e;
    return r;
}

int dc_fsync(lr_state *s, unsigned d, int fd)
{
    if (direct(s, d))
        return fsync(fd);
    lr_dcall *c = new_call(DC_FSYNC, NULL, NULL);
    if (c)
        c->fd = fd;
    return (int)finish(s, d, c);
}

int dc_stat(lr_state *s, unsigned d, const char *path, struct stat *st)
{
    if (direct(s, d))
        return stat(path, st);
    return stat_call(s, d, new_call(DC_STAT, path, NULL), st);
}

int dc_statvfs(lr_state *s, unsigned d, const char *path, struct statvfs *sv)
{
    if (direct(s, d))
        return statvfs(path, sv);
    lr_dcall *c = new_call(DC_STATVFS, path, NULL);
    if (!c) {
        errno = ENOMEM;
        return -1;
    }
    if (!run(s, d, c))
        return -1;
    int r = (int)c->ret, e = c->err;
    if (r == 0)
        *sv = c->sv;
    free_call(c);
    if (r < 0)
        errno = e;
    return r;
}

ssize_t dc_readlink(lr_state *s, unsigned d, const char *path, char *buf,
                    size_t size)
{
    if (direct(s, d))
        return readlink(path, buf, size);
    return buf_call(s, d, new_call(DC_READLINK, path, NULL), buf, size);
}
