#define _GNU_SOURCE   /* pthread_rwlockattr_setkind_np */
#include "state.h"
#include "dcall.h"
#include "drive.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include <sys/statvfs.h>

static void dindex_clear(lr_state *s);

lr_state *g_state = NULL;

static pthread_once_t s_rng_once = PTHREAD_ONCE_INIT;
static void s_seed_rng(void) { srandom((unsigned int)time(NULL)); }

int state_init(lr_state *s, const lr_config *cfg)
{
    unsigned i;

    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;

    for (i = 0; i < cfg->drive_count; i++) {
        lr_drive *d = &s->drives[i];
        snprintf(d->name, sizeof(d->name), "%s", cfg->drives[i].name);
        snprintf(d->dir,  sizeof(d->dir),  "%s", cfg->drives[i].dir);
        size_t len = strlen(d->dir);
        if (len > 0 && d->dir[len-1] != '/') {
            if (len + 1 < PATH_MAX) {
                d->dir[len]   = '/';
                d->dir[len+1] = '\0';
            }
        }
        d->idx = i;
        alloc_init(&d->pos_alloc);
    }
    s->drive_count = cfg->drive_count;

    lr_hash_init(&s->file_table);
    lr_list_init(&s->file_list);

    lr_hash_init(&s->dir_table);
    lr_list_init(&s->dir_list);

    lr_hash_init(&s->symlink_table);
    lr_list_init(&s->symlink_list);

    lr_hash_init(&s->dnode_table);
    s->dindex_bad = s->dnode_table.buckets == NULL;

    s->lock_fd  = -1;
    s->next_ino = LR_INO_ROOT + 1;

    /* All three locks have many shared holders and exclusive ones that must
     * not starve: parity_lock and write_lock (drain threads and writers;
     * a scrub, a recovery), state_lock (drain threads, one per position
     * without a gap; every create, write and rename).  The default lets new
     * shared holders in ahead of a waiting exclusive one, which under a
     * parallel drain or steady writing would never get its turn.  None is
     * ever taken shared twice by one thread (that would deadlock now). */
    pthread_rwlockattr_t attr;
    pthread_rwlockattr_init(&attr);
    pthread_rwlockattr_setkind_np(&attr,
                                  PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
    if (pthread_rwlock_init(&s->state_lock, &attr) != 0) {
        pthread_rwlockattr_destroy(&attr);
        fprintf(stderr, "state_init: rwlock_init failed\n");
        return -1;
    }
    if (pthread_rwlock_init(&s->parity_lock, &attr) != 0) {
        pthread_rwlockattr_destroy(&attr);
        pthread_rwlock_destroy(&s->state_lock);
        fprintf(stderr, "state_init: rwlock_init failed\n");
        return -1;
    }
    if (pthread_rwlock_init(&s->write_lock, &attr) != 0) {
        pthread_rwlockattr_destroy(&attr);
        pthread_rwlock_destroy(&s->parity_lock);
        pthread_rwlock_destroy(&s->state_lock);
        fprintf(stderr, "state_init: rwlock_init failed\n");
        return -1;
    }
    pthread_rwlockattr_destroy(&attr);

    return 0;
}

void state_done(lr_state *s)
{
    unsigned i;

    /* Free all file records */
    lr_list_node *node = lr_list_head(&s->file_list);
    while (node) {
        lr_list_node *next = node->next;
        lr_file_free(node->data);
        node = next;
    }
    lr_hash_done(&s->file_table);

    /* Free all dir records */
    node = lr_list_head(&s->dir_list);
    while (node) {
        lr_list_node *next = node->next;
        lr_dir_free(node->data);
        node = next;
    }
    lr_hash_done(&s->dir_table);

    /* Free all symlink records */
    node = lr_list_head(&s->symlink_list);
    while (node) {
        lr_list_node *next = node->next;
        lr_symlink_free(node->data);
        node = next;
    }
    lr_hash_done(&s->symlink_table);

    dindex_clear(s);
    lr_hash_done(&s->dnode_table);

    for (i = 0; i < s->gone_count; i++)
        free(s->gone[i].vpath);
    free(s->gone);
    s->gone = NULL;
    s->gone_count = s->gone_cap = 0;

    for (i = 0; i < s->drive_count; i++)
        alloc_done(&s->drives[i].pos_alloc);

    for (i = 0; i < LR_DRIVE_MAX; i++) {
        free(s->pos_index[i]);
        s->pos_index[i] = NULL;
    }
    free(s->recover_dirty);
    for (i = 0; i < s->nreserved; i++)
        free(s->reserved[i]);
    free(s->reserved);

    pthread_rwlock_destroy(&s->write_lock);
    pthread_rwlock_destroy(&s->parity_lock);
    pthread_rwlock_destroy(&s->state_lock);
    memset(s, 0, sizeof(*s));
}

/* ------------------------------------------------------------------ */
/* Records and their paths                                              */
/* ------------------------------------------------------------------ */

/* a + b, on the heap; NULL when memory ran out. */
static char *path_cat(const char *a, const char *b)
{
    size_t al = strlen(a), bl = strlen(b);
    char *p = malloc(al + bl + 1);
    if (p) {
        memcpy(p, a, al);
        memcpy(p + al, b, bl + 1);
    }
    return p;
}

/* The real path of vpath on drive d: its directory and the vpath without
 * the leading slash. */
static char *make_real_path(lr_state *s, unsigned d, const char *vpath)
{
    return path_cat(s->drives[d].dir, vpath[0] == '/' ? vpath + 1 : vpath);
}

lr_file *lr_file_new(lr_state *s, unsigned drive_idx, const char *vpath)
{
    lr_file *f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    f->drive_idx = drive_idx;
    if (lr_file_set_path(s, f, vpath) != 0) {
        free(f);
        return NULL;
    }
    return f;
}

int lr_file_set_path(lr_state *s, lr_file *f, const char *vpath)
{
    char *v = strdup(vpath);
    char *r = v ? make_real_path(s, f->drive_idx, vpath) : NULL;
    if (!r) {
        free(v);
        return -1;
    }
    free(f->vpath);
    free(f->real_path);
    f->vpath     = v;
    f->real_path = r;
    return 0;
}

void lr_file_free(lr_file *f)
{
    if (!f)
        return;
    free(f->vpath);
    free(f->real_path);
    free(f);
}

lr_dir *lr_dir_new(const char *vpath)
{
    lr_dir *d = calloc(1, sizeof(*d));
    if (d && !(d->vpath = strdup(vpath))) {
        free(d);
        d = NULL;
    }
    return d;
}

void lr_dir_free(lr_dir *d)
{
    if (!d)
        return;
    free(d->vpath);
    free(d);
}

lr_symlink *lr_symlink_new(const char *vpath, const char *target)
{
    lr_symlink *sl = calloc(1, sizeof(*sl));
    if (!sl)
        return NULL;
    sl->vpath  = strdup(vpath);
    sl->target = strdup(target);
    if (!sl->vpath || !sl->target) {
        lr_symlink_free(sl);
        return NULL;
    }
    return sl;
}

void lr_symlink_free(lr_symlink *sl)
{
    if (!sl)
        return;
    free(sl->vpath);
    free(sl->target);
    free(sl);
}

/* ------------------------------------------------------------------ */
/* Directory index                                                      */
/* ------------------------------------------------------------------ */

static int dnode_compare(const void *arg, const void *obj)
{
    return strcmp((const char *)arg, ((const lr_dnode *)obj)->vpath) != 0;
}

static int dchild_compare(const void *arg, const void *obj)
{
    return strcmp((const char *)arg, ((const lr_dchild *)obj)->name) != 0;
}

static lr_dnode *dnode_find(lr_state *s, const char *vpath)
{
    return (lr_dnode *)lr_hash_search(&s->dnode_table, lr_hash_string(vpath),
                                      dnode_compare, vpath);
}

static void dnode_free(lr_dnode *n)
{
    for (uint32_t b = 0; b < n->children.nbuckets; b++) {
        lr_hash_node *c = n->children.buckets[b];
        while (c) {
            lr_hash_node *next = c->next;
            free(c->data);
            c = next;
        }
    }
    lr_hash_done(&n->children);
    free(n);
}

/* Empty the index (state_done, or memory ran out keeping it). */
static void dindex_clear(lr_state *s)
{
    lr_hash *t = &s->dnode_table;
    for (uint32_t b = 0; b < t->nbuckets; b++) {
        lr_hash_node *c = t->buckets[b];
        while (c) {
            lr_hash_node *next = c->next;
            dnode_free((lr_dnode *)c->data);
            c = next;
        }
        t->buckets[b] = NULL;
    }
    t->count = 0;
}

static void dindex_give_up(lr_state *s)
{
    if (!s->dindex_bad)
        fprintf(stderr, "state: out of memory for the directory index; "
                        "directory lookups scan every record from now on\n");
    s->dindex_bad = 1;
    dindex_clear(s);
}

/* The proper ancestors of vpath, each with the name of its child on the way
 * to vpath: "/a/b/c" gives ("/", "a"), ("/a", "b"), ("/a/b", "c").  fn
 * returns nonzero to stop.  anc and name are NUL-terminated scratch copies. */
static int for_each_ancestor(const char *vpath,
                             int (*fn)(lr_state *, const char *anc,
                                       const char *name),
                             lr_state *s)
{
    char   anc[PATH_MAX], name[PATH_MAX];
    size_t len = strlen(vpath);
    if (vpath[0] != '/' || len >= sizeof(anc))
        return 0;
    const char *p = vpath + 1;
    size_t anc_len = 1;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        if (clen == 0)
            return 0;               /* "//" or a trailing slash: not a vpath */
        memcpy(anc, vpath, anc_len);
        anc[anc_len] = '\0';
        memcpy(name, p, clen);
        name[clen] = '\0';
        int rc = fn(s, anc, name);
        if (rc)
            return rc;
        if (!slash)
            break;
        anc_len = (size_t)(slash - vpath);
        p = slash + 1;
    }
    return 0;
}

static int dindex_ref(lr_state *s, const char *anc, const char *name)
{
    lr_dnode *n = dnode_find(s, anc);
    if (!n) {
        size_t al = strlen(anc);
        n = calloc(1, sizeof(*n) + al + 1);
        if (!n)
            return -1;
        memcpy(n->vpath, anc, al + 1);
        lr_hash_init(&n->children);
        if (!n->children.buckets) {
            free(n);
            return -1;
        }
        lr_hash_insert(&s->dnode_table, &n->node, n, lr_hash_string(anc));
    }
    uint32_t h = lr_hash_string(name);
    lr_dchild *c = (lr_dchild *)lr_hash_search(&n->children, h,
                                               dchild_compare, name);
    if (!c) {
        size_t nl = strlen(name);
        c = calloc(1, sizeof(*c) + nl + 1);
        if (!c)
            return -1;      /* n stays, with below as it was: still right */
        memcpy(c->name, name, nl + 1);
        lr_hash_insert(&n->children, &c->node, c, h);
    }
    n->below++;
    c->refs++;
    return 0;
}

static int dindex_unref(lr_state *s, const char *anc, const char *name)
{
    lr_dnode *n = dnode_find(s, anc);
    lr_dchild *c = n ? (lr_dchild *)lr_hash_search(&n->children,
                                                   lr_hash_string(name),
                                                   dchild_compare, name)
                     : NULL;
    if (!c || c->refs == 0 || n->below == 0)
        return -1;          /* the index does not match the records */
    if (--c->refs == 0) {
        lr_hash_remove(&n->children, &c->node);
        free(c);
    }
    if (--n->below == 0) {
        lr_hash_remove(&s->dnode_table, &n->node);
        dnode_free(n);
    }
    return 0;
}

/* A record at vpath came or went.  Caller holds state_lock for writing. */
static void dindex_add(lr_state *s, const char *vpath)
{
    if (!s->dindex_bad && for_each_ancestor(vpath, dindex_ref, s) != 0)
        dindex_give_up(s);
}

static void dindex_remove(lr_state *s, const char *vpath)
{
    if (!s->dindex_bad && for_each_ancestor(vpath, dindex_unref, s) != 0)
        dindex_give_up(s);
}

int state_dir_below(lr_state *s, const char *vpath)
{
    if (s->dindex_bad)
        return -1;
    lr_dnode *n = dnode_find(s, vpath);
    return n && n->below > 0;
}

int state_dir_children(lr_state *s, const char *vpath,
                       int (*fn)(const char *name, void *arg), void *arg)
{
    if (s->dindex_bad)
        return -1;
    lr_dnode *n = dnode_find(s, vpath);
    if (!n)
        return 0;
    for (uint32_t b = 0; b < n->children.nbuckets; b++)
        for (lr_hash_node *c = n->children.buckets[b]; c; c = c->next) {
            int rc = fn(((lr_dchild *)c->data)->name, arg);
            if (rc)
                return rc;
        }
    return 0;
}

/* A record is being made at vpath (self: a directory, or a directory renamed
 * there): directories to remove from drives at the paths above it, and at
 * vpath itself for a directory, are wanted again (lr_gone). */
static void gone_wanted(lr_state *s, const char *vpath, int self)
{
    size_t n = strlen(vpath);
    for (unsigned i = 0; i < s->gone_count; ) {
        const char *g  = s->gone[i].vpath;
        size_t      gl = strlen(g);
        int hit = gl == n ? self && memcmp(g, vpath, n) == 0
                          : gl < n && memcmp(g, vpath, gl) == 0 && vpath[gl] == '/';
        if (hit)
            state_drop_gone(s, i);
        else
            i++;
    }
}

void state_insert_file(lr_state *s, lr_file *f)
{
    if (!f->ino)
        f->ino = s->next_ino++;
    if (s->gone_count)
        gone_wanted(s, f->vpath, 0);
    uint32_t h = lr_hash_string(f->vpath);
    lr_hash_insert(&s->file_table, &f->vpath_node, f, h);
    lr_list_insert_tail(&s->file_list, &f->list_node, f);
    dindex_add(s, f->vpath);
}

static int find_compare(const void *arg, const void *obj)
{
    const char    *vpath = (const char *)arg;
    const lr_file *f     = (const lr_file *)obj;
    return strcmp(vpath, f->vpath) != 0; /* 0 = match */
}

lr_file *state_find_file(lr_state *s, const char *vpath)
{
    uint32_t h = lr_hash_string(vpath);
    return (lr_file *)lr_hash_search(&s->file_table, h, find_compare, vpath);
}

void state_unlink_file(lr_state *s, lr_file *f)
{
    lr_hash_remove(&s->file_table, &f->vpath_node);
    lr_list_remove(&s->file_list, &f->list_node);
    dindex_remove(s, f->vpath);
}

lr_file *state_remove_file(lr_state *s, const char *vpath)
{
    lr_file *f = state_find_file(s, vpath);
    if (f)
        state_unlink_file(s, f);
    return f;
}

/* ------------------------------------------------------------------ */
/* Directory table                                                      */
/* ------------------------------------------------------------------ */

static int dir_find_compare(const void *arg, const void *obj)
{
    const char   *vpath = (const char *)arg;
    const lr_dir *d     = (const lr_dir *)obj;
    return strcmp(vpath, d->vpath) != 0; /* 0 = match */
}

void state_insert_dir(lr_state *s, lr_dir *d)
{
    if (!d->ino)
        d->ino = s->next_ino++;
    if (s->gone_count)
        gone_wanted(s, d->vpath, 1);
    uint32_t h = lr_hash_string(d->vpath);
    lr_hash_insert(&s->dir_table, &d->vpath_node, d, h);
    lr_list_insert_tail(&s->dir_list, &d->list_node, d);
    dindex_add(s, d->vpath);
}

lr_dir *state_find_dir(lr_state *s, const char *vpath)
{
    uint32_t h = lr_hash_string(vpath);
    return (lr_dir *)lr_hash_search(&s->dir_table, h, dir_find_compare, vpath);
}

lr_dir *state_remove_dir(lr_state *s, const char *vpath)
{
    lr_dir *d = state_find_dir(s, vpath);
    if (!d)
        return NULL;
    lr_hash_remove(&s->dir_table, &d->vpath_node);
    lr_list_remove(&s->dir_list, &d->list_node);
    dindex_remove(s, d->vpath);
    return d;
}

/* ------------------------------------------------------------------ */
/* Symlink table                                                        */
/* ------------------------------------------------------------------ */

static int symlink_find_compare(const void *arg, const void *obj)
{
    const char       *vpath = (const char *)arg;
    const lr_symlink *sl    = (const lr_symlink *)obj;
    return strcmp(vpath, sl->vpath) != 0; /* 0 = match */
}

void state_insert_symlink(lr_state *s, lr_symlink *sl)
{
    if (!sl->ino)
        sl->ino = s->next_ino++;
    if (s->gone_count)
        gone_wanted(s, sl->vpath, 0);
    uint32_t h = lr_hash_string(sl->vpath);
    lr_hash_insert(&s->symlink_table, &sl->vpath_node, sl, h);
    lr_list_insert_tail(&s->symlink_list, &sl->list_node, sl);
    dindex_add(s, sl->vpath);
}

lr_symlink *state_find_symlink(lr_state *s, const char *vpath)
{
    uint32_t h = lr_hash_string(vpath);
    return (lr_symlink *)lr_hash_search(&s->symlink_table, h,
                                        symlink_find_compare, vpath);
}

lr_symlink *state_remove_symlink(lr_state *s, const char *vpath)
{
    lr_symlink *sl = state_find_symlink(s, vpath);
    if (!sl)
        return NULL;
    lr_hash_remove(&s->symlink_table, &sl->vpath_node);
    lr_list_remove(&s->symlink_list, &sl->list_node);
    dindex_remove(s, sl->vpath);
    return sl;
}

void state_move_symlink(lr_state *s, lr_symlink *sl, char *to)
{
    lr_hash_remove(&s->symlink_table, &sl->vpath_node);
    dindex_remove(s, sl->vpath);
    free(sl->vpath);
    sl->vpath = to;
    lr_hash_insert(&s->symlink_table, &sl->vpath_node, sl,
                   lr_hash_string(sl->vpath));
    dindex_add(s, sl->vpath);
    if (s->gone_count)
        gone_wanted(s, sl->vpath, 0);
}

unsigned state_pick_drive(lr_state *s)
{
    return state_pick_drive_except(s, NULL);
}

unsigned state_pick_drive_except(lr_state *s, const unsigned char *skip)
{
    unsigned i;

    if (s->drive_count == 0)
        return UINT32_MAX; /* caller must check */

    /* Which drives may take a new file at all: not missing, not read-only,
     * not already tried by the caller. */
    int      usable[LR_DRIVE_MAX];
    uint64_t free_bytes[LR_DRIVE_MAX];
    unsigned nusable = 0;
    for (i = 0; i < s->drive_count; i++) {
        struct statvfs sv;
        usable[i]     = (!skip || !skip[i]) && drive_usable(s, i);
        free_bytes[i] = 0;
        if (usable[i]) {
            if (dc_statvfs(s, i, s->drives[i].dir, &sv) != 0 ||
                (sv.f_flag & ST_RDONLY))
                usable[i] = 0;
            else
                free_bytes[i] = (uint64_t)sv.f_bavail * sv.f_frsize;
        }
        nusable += usable[i];
    }
    if (nusable == 0)
        return UINT32_MAX;

    unsigned writers[LR_DRIVE_MAX];
    for (i = 0; i < s->drive_count; i++)
        writers[i] = s->drives[i].writers;
    double r = 0.0;
    if (s->cfg.placement_policy == LR_PLACE_PFRD) {
        pthread_once(&s_rng_once, s_seed_rng);
        r = (double)random() / ((double)RAND_MAX + 1.0);
    }
    return state_place(s->cfg.placement_policy,
                       s->cfg.min_free_bytes > s->cfg.block_size
                           ? s->cfg.min_free_bytes : s->cfg.block_size,
                       s->drive_count, usable, free_bytes, writers, r,
                       &s->rr_next);
}

unsigned state_place(int policy, uint64_t floor, unsigned n,
                     const int *usable, const uint64_t *free_bytes,
                     const unsigned *writers, double r, unsigned *rr_next)
{
    unsigned i, best = UINT32_MAX;

    /* Drives below the free-space floor take new files only when every
     * drive is below it; then the one with the most space left does. */
    int      ok[LR_DRIVE_MAX];
    unsigned nok = 0, nusable = 0;
    for (i = 0; i < n; i++) {
        ok[i]    = usable[i] && free_bytes[i] >= floor;
        nok     += ok[i];
        nusable += usable[i] != 0;
    }
    if (nusable == 0)
        return UINT32_MAX;
    if (nok == 0) {
        uint64_t most = 0;
        for (i = 0; i < n; i++)
            if (usable[i] && (best == UINT32_MAX || free_bytes[i] > most)) {
                most = free_bytes[i];
                best = i;
            }
        return best;
    }

    if (policy == LR_PLACE_ROUNDROBIN) {
        for (;;) {
            unsigned idx = *rr_next % n;
            (*rr_next)++;
            if (ok[idx])
                return idx;
        }
    }

    if (policy == LR_PLACE_LFS) {
        /* Least free space above the floor: fill the fullest drive first. */
        uint64_t least = UINT64_MAX;
        for (i = 0; i < n; i++)
            if (ok[i] && free_bytes[i] < least) {
                least = free_bytes[i];
                best  = i;
            }
        return best;
    }

    /* mostfree and pfrd weigh each drive's free space by the files being
     * written on it: files created close together would otherwise all see
     * the same figures and land on one drive, which then fills while the
     * others stay empty. */
    uint64_t weight[LR_DRIVE_MAX];
    for (i = 0; i < n; i++)
        weight[i] = ok[i] ? free_bytes[i] / (1 + writers[i]) : 0;

    if (policy == LR_PLACE_PFRD) {
        /* Probabilistic: each drive's selection probability is proportional
         * to its weight. */
        uint64_t total = 0;
        for (i = 0; i < n; i++)
            total += weight[i];
        uint64_t threshold = (uint64_t)(r * (double)total);
        uint64_t accum = 0;
        for (i = 0; i < n; i++) {
            if (!ok[i])
                continue;
            best = i;
            accum += weight[i];
            if (threshold < accum)
                return i;
        }
        return best; /* rounding fallback: the last eligible drive */
    }

    /* MOSTFREE (default) */
    uint64_t best_w = 0;
    for (i = 0; i < n; i++)
        if (ok[i] && (best == UINT32_MAX || weight[i] > best_w)) {
            best_w = weight[i];
            best   = i;
        }
    return best;
}

/* ------------------------------------------------------------------ */
/* Position index                                                       */
/* ------------------------------------------------------------------ */

static int pos_entry_cmp(const void *a, const void *b)
{
    const lr_pos_entry *pa = (const lr_pos_entry *)a;
    const lr_pos_entry *pb = (const lr_pos_entry *)b;
    if (pa->pos_start < pb->pos_start) return -1;
    if (pa->pos_start > pb->pos_start) return  1;
    return 0;
}

void state_rebuild_pos_index(lr_state *s, unsigned drive_idx)
{
    /* Files with no blocks occupy no position and stay out of the index: a
     * truncated file keeps a stale parity_pos_start, and such an entry in the
     * middle of another file's range would send the binary search the wrong
     * way. */
    uint32_t count = 0;
    lr_list_node *node = lr_list_head(&s->file_list);
    while (node) {
        lr_file *f = (lr_file *)node->data;
        if (f->drive_idx == drive_idx && f->block_count > 0)
            count++;
        node = node->next;
    }

    /* The new array first: the old one may point at records that are gone,
     * so it cannot be kept, but without a new one lookups must not see an
     * empty index (they would take every block for a hole). */
    uint32_t      cap = count < 16 ? 16 : count;
    lr_pos_entry *arr = malloc(cap * sizeof(lr_pos_entry));
    free(s->pos_index[drive_idx]);
    s->pos_index[drive_idx]       = arr;
    s->pos_index_count[drive_idx] = 0;
    s->pos_index_cap[drive_idx]   = arr ? cap : 0;
    if (!arr) {
        if (!s->pos_index_bad[drive_idx])
            fprintf(stderr, "liveraid: out of memory for the position index "
                            "of drive '%s'; lookups scan the file list\n",
                    s->drives[drive_idx].name);
        s->pos_index_bad[drive_idx] = 1;
        return;
    }
    s->pos_index_bad[drive_idx] = 0;

    uint32_t i = 0;
    node = lr_list_head(&s->file_list);
    while (node) {
        lr_file *f = (lr_file *)node->data;
        if (f->drive_idx == drive_idx && f->block_count > 0) {
            arr[i].pos_start   = f->parity_pos_start;
            arr[i].block_count = f->block_count;
            arr[i].file        = f;
            i++;
        }
        node = node->next;
    }

    qsort(arr, count, sizeof(lr_pos_entry), pos_entry_cmp);
    s->pos_index_count[drive_idx] = count;
}

void state_rebuild_pos_indexes(lr_state *s)
{
    /* One walk to count and one to fill, whatever the number of drives:
     * calling state_rebuild_pos_index per drive walks the list twice per
     * drive.  A drive whose array cannot be had falls back to that. */
    uint32_t count[LR_DRIVE_MAX] = { 0 };
    lr_list_node *node;
    for (node = lr_list_head(&s->file_list); node; node = node->next) {
        lr_file *f = (lr_file *)node->data;
        if (f->block_count > 0 && f->drive_idx < s->drive_count)
            count[f->drive_idx]++;
    }

    lr_pos_entry *arr[LR_DRIVE_MAX];
    int failed = 0;
    for (unsigned d = 0; d < s->drive_count; d++) {
        uint32_t cap = count[d] < 16 ? 16 : count[d];
        arr[d] = malloc(cap * sizeof(lr_pos_entry));
        free(s->pos_index[d]);
        s->pos_index[d]       = arr[d];
        s->pos_index_count[d] = 0;
        s->pos_index_cap[d]   = arr[d] ? cap : 0;
        failed |= !arr[d];
    }

    uint32_t fill[LR_DRIVE_MAX] = { 0 };
    for (node = lr_list_head(&s->file_list); node; node = node->next) {
        lr_file *f = (lr_file *)node->data;
        unsigned d = f->drive_idx;
        if (f->block_count == 0 || d >= s->drive_count || !arr[d])
            continue;
        lr_pos_entry *e = &arr[d][fill[d]++];
        e->pos_start   = f->parity_pos_start;
        e->block_count = f->block_count;
        e->file        = f;
    }

    for (unsigned d = 0; d < s->drive_count; d++) {
        if (!arr[d])
            continue;
        qsort(arr[d], count[d], sizeof(lr_pos_entry), pos_entry_cmp);
        s->pos_index_count[d] = count[d];
        s->pos_index_bad[d]   = 0;
    }
    if (failed)
        for (unsigned d = 0; d < s->drive_count; d++)
            if (!arr[d])
                state_rebuild_pos_index(s, d);  /* reports, marks it bad */
}

/* Index of the first entry whose pos_start is >= pos. */
static uint32_t index_lower_bound(const lr_pos_entry *arr, uint32_t count,
                                  uint32_t pos)
{
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (arr[mid].pos_start < pos)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* Remove f's entry, which starts at start.  Returns 0, or -1 if there is
 * none (the index disagrees with the records). */
static int index_drop(lr_state *s, unsigned d, const lr_file *f, uint32_t start)
{
    lr_pos_entry *arr   = s->pos_index[d];
    uint32_t      count = s->pos_index_count[d];
    /* Entries never share a start unless the content file was corrupt, but
     * look at all that do. */
    for (uint32_t i = index_lower_bound(arr, count, start);
         i < count && arr[i].pos_start == start; i++) {
        if (arr[i].file == f) {
            memmove(&arr[i], &arr[i + 1], (count - i - 1) * sizeof(lr_pos_entry));
            s->pos_index_count[d]--;
            return 0;
        }
    }
    return -1;
}

static int index_add(lr_state *s, unsigned d, lr_file *f)
{
    if (s->pos_index_count[d] == s->pos_index_cap[d]) {
        uint32_t nc = s->pos_index_cap[d] ? s->pos_index_cap[d] * 2 : 16;
        lr_pos_entry *p = realloc(s->pos_index[d], nc * sizeof(lr_pos_entry));
        if (!p)
            return -1;
        s->pos_index[d]     = p;
        s->pos_index_cap[d] = nc;
    }
    lr_pos_entry *arr   = s->pos_index[d];
    uint32_t      count = s->pos_index_count[d];
    uint32_t      i     = index_lower_bound(arr, count, f->parity_pos_start);
    memmove(&arr[i + 1], &arr[i], (count - i) * sizeof(lr_pos_entry));
    arr[i].pos_start   = f->parity_pos_start;
    arr[i].block_count = f->block_count;
    arr[i].file        = f;
    s->pos_index_count[d]++;
    return 0;
}

void state_index_update(lr_state *s, lr_file *f, uint32_t old_start,
                        uint32_t old_count)
{
    unsigned d = f->drive_idx;
    if (old_count == f->block_count &&
        (old_count == 0 || old_start == f->parity_pos_start))
        return;
    if (s->pos_index_bad[d]) {
        state_rebuild_pos_index(s, d);
        return;
    }
    if (old_count > 0) {
        /* Same start, still has blocks: only its length changed. */
        if (f->block_count > 0 && f->parity_pos_start == old_start) {
            lr_pos_entry *arr   = s->pos_index[d];
            uint32_t      count = s->pos_index_count[d];
            for (uint32_t i = index_lower_bound(arr, count, old_start);
                 i < count && arr[i].pos_start == old_start; i++)
                if (arr[i].file == f) {
                    arr[i].block_count = f->block_count;
                    return;
                }
            state_rebuild_pos_index(s, d);
            return;
        }
        if (index_drop(s, d, f, old_start) != 0) {
            state_rebuild_pos_index(s, d);
            return;
        }
    }
    if (f->block_count > 0 && index_add(s, d, f) != 0)
        state_rebuild_pos_index(s, d);   /* marks the index bad if it fails */
}

void state_index_remove(lr_state *s, lr_file *f)
{
    unsigned d = f->drive_idx;
    if (f->block_count == 0)
        return;
    if (s->pos_index_bad[d] || index_drop(s, d, f, f->parity_pos_start) != 0) {
        /* Rebuilt from file_list, which must not hold f any more: callers
         * remove it from the list first. */
        state_rebuild_pos_index(s, d);
    }
}

lr_file *state_find_file_at_pos(lr_state *s, unsigned drive_idx, uint32_t pos)
{
    if (s->pos_index_bad[drive_idx]) {
        for (lr_list_node *node = lr_list_head(&s->file_list); node;
             node = node->next) {
            lr_file *f = (lr_file *)node->data;
            if (f->drive_idx == drive_idx && f->block_count > 0 &&
                pos >= f->parity_pos_start &&
                pos - f->parity_pos_start < f->block_count)
                return f;
        }
        return NULL;
    }

    lr_pos_entry *arr   = s->pos_index[drive_idx];
    uint32_t      count = s->pos_index_count[drive_idx];
    int lo = 0, hi = (int)count - 1;

    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        lr_pos_entry *e = &arr[mid];
        if (pos >= e->pos_start && pos - e->pos_start < e->block_count)
            return e->file;
        if (pos < e->pos_start)
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return NULL;
}

/*--------------------------------------------------------------------
 * Threads
 *------------------------------------------------------------------*/

int lr_thread_create(pthread_t *t, void *(*fn)(void *), void *arg)
{
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    int rc = pthread_create(t, NULL, fn, arg);     /* inherits the mask */
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return rc;
}

/*--------------------------------------------------------------------
 * Whole-tree operations
 *------------------------------------------------------------------*/

/* Is vpath `from` itself, or something below it? */
static int in_tree(const char *vpath, const char *from, size_t from_len)
{
    return strncmp(vpath, from, from_len) == 0 &&
           (vpath[from_len] == '/' || vpath[from_len] == '\0');
}

/* The records at or below a directory, gathered before any is changed. */
typedef struct {
    lr_state *s;
    void    **rec[3];           /* files, directory records, symlinks */
    size_t    n[3], cap[3];
    void    **todo;             /* directories (char *) still to look in */
    size_t    ntodo, captodo;
    int       oom;
} tree_set;

enum { TS_FILE, TS_DIR, TS_LINK };

static int grow_push(void ***a, size_t *n, size_t *cap, void *x)
{
    if (*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 16;
        void **na = realloc(*a, nc * sizeof(*na));
        if (!na)
            return -1;
        *a   = na;
        *cap = nc;
    }
    (*a)[(*n)++] = x;
    return 0;
}

static void tree_add(tree_set *t, int kind, void *r)
{
    if (r && grow_push(&t->rec[kind], &t->n[kind], &t->cap[kind], r) != 0)
        t->oom = 1;
}

/* Whatever records are at exactly vpath; a directory with records below
 * it is queued, taking vpath (freed otherwise). */
static void tree_take(tree_set *t, char *vpath)
{
    tree_add(t, TS_FILE, state_find_file(t->s, vpath));
    tree_add(t, TS_DIR,  state_find_dir(t->s, vpath));
    tree_add(t, TS_LINK, state_find_symlink(t->s, vpath));
    if (!t->oom && dnode_find(t->s, vpath)) {
        if (grow_push(&t->todo, &t->ntodo, &t->captodo, vpath) == 0)
            return;
        t->oom = 1;
    }
    free(vpath);
}

typedef struct {
    tree_set   *t;
    const char *dir;
} tree_child_ctx;

static int tree_child(const char *name, void *arg)
{
    tree_child_ctx *c = arg;
    size_t dl = strlen(c->dir), nl = strlen(name);
    int    root = dl == 1;              /* "/" */
    char  *p = malloc(dl + nl + 2);
    if (!p)
        return c->t->oom = 1;
    memcpy(p, c->dir, dl);
    size_t at = root ? dl : dl + 1;
    p[dl] = '/';
    memcpy(p + at, name, nl + 1);
    tree_take(c->t, p);
    return c->t->oom;
}

/* Gather the records at or below from: through the directory index, in
 * time proportional to how many there are, or by walking every record when
 * the index is not in use.  0, or -1 when memory ran out. */
static int tree_gather(lr_state *s, const char *from, tree_set *t)
{
    memset(t, 0, sizeof(*t));
    t->s = s;
    size_t from_len = strlen(from);
    lr_list_node *node;

    if (s->dindex_bad) {
        for (node = lr_list_head(&s->file_list); node; node = node->next)
            if (in_tree(((lr_file *)node->data)->vpath, from, from_len))
                tree_add(t, TS_FILE, node->data);
        for (node = lr_list_head(&s->dir_list); node; node = node->next)
            if (in_tree(((lr_dir *)node->data)->vpath, from, from_len))
                tree_add(t, TS_DIR, node->data);
        for (node = lr_list_head(&s->symlink_list); node; node = node->next)
            if (in_tree(((lr_symlink *)node->data)->vpath, from, from_len))
                tree_add(t, TS_LINK, node->data);
        return t->oom ? -1 : 0;
    }

    char *start = strdup(from);
    if (!start)
        return -1;
    tree_take(t, start);
    while (!t->oom && t->ntodo > 0) {
        char *dir = t->todo[--t->ntodo];
        tree_child_ctx c = { t, dir };
        state_dir_children(s, dir, tree_child, &c);
        free(dir);
    }
    return t->oom ? -1 : 0;
}

static void tree_done(tree_set *t)
{
    for (size_t k = 0; k < t->ntodo; k++)
        free(t->todo[k]);
    free(t->todo);
    for (int k = 0; k < 3; k++)
        free(t->rec[k]);
}

int state_rename_tree(lr_state *s, const char *from, const char *to)
{
    size_t from_len = strlen(from);

    /* Every new path is made before anything changes: running out of
     * memory part way must leave the tree as it was. */
    tree_set t;
    if (tree_gather(s, from, &t) != 0) {
        tree_done(&t);
        return -1;
    }
    size_t nf = t.n[TS_FILE], nd = t.n[TS_DIR], nl = t.n[TS_LINK];
    size_t n = nf + nd + nl;
    if (n == 0) {
        tree_done(&t);
        return 0;
    }

    char **nv = calloc(n, sizeof(*nv));     /* new vpaths */
    char **nr = calloc(n, sizeof(*nr));     /* new real paths (files) */
    size_t i;
    if (!nv || !nr)
        goto oom;
    for (i = 0; i < nf; i++) {
        lr_file *f = t.rec[TS_FILE][i];
        nv[i] = path_cat(to, f->vpath + from_len);
        nr[i] = nv[i] ? make_real_path(s, f->drive_idx, nv[i]) : NULL;
        if (!nr[i])
            goto oom;
    }
    for (size_t k = 0; k < nd; k++, i++)
        if (!(nv[i] = path_cat(to, ((lr_dir *)t.rec[TS_DIR][k])->vpath + from_len)))
            goto oom;
    for (size_t k = 0; k < nl; k++, i++)
        if (!(nv[i] = path_cat(to, ((lr_symlink *)t.rec[TS_LINK][k])->vpath + from_len)))
            goto oom;

    for (i = 0; i < nf; i++) {
        lr_file *f = t.rec[TS_FILE][i];
        lr_hash_remove(&s->file_table, &f->vpath_node);
        dindex_remove(s, f->vpath);
        free(f->vpath);
        free(f->real_path);
        f->vpath     = nv[i];
        f->real_path = nr[i];
        dindex_add(s, f->vpath);
        lr_hash_insert(&s->file_table, &f->vpath_node, f,
                       lr_hash_string(f->vpath));
    }
    for (size_t k = 0; k < nd; k++, i++) {
        lr_dir *d = t.rec[TS_DIR][k];
        lr_hash_remove(&s->dir_table, &d->vpath_node);
        dindex_remove(s, d->vpath);
        free(d->vpath);
        d->vpath = nv[i];
        dindex_add(s, d->vpath);
        lr_hash_insert(&s->dir_table, &d->vpath_node, d,
                       lr_hash_string(d->vpath));
    }
    for (size_t k = 0; k < nl; k++, i++) {
        lr_symlink *sl = t.rec[TS_LINK][k];
        lr_hash_remove(&s->symlink_table, &sl->vpath_node);
        dindex_remove(s, sl->vpath);
        free(sl->vpath);
        sl->vpath = nv[i];
        dindex_add(s, sl->vpath);
        lr_hash_insert(&s->symlink_table, &sl->vpath_node, sl,
                       lr_hash_string(sl->vpath));
    }
    free(nv);
    free(nr);
    tree_done(&t);
    if (s->gone_count)
        gone_wanted(s, to, 1);
    return 0;

oom:
    for (size_t k = 0; nv && nr && k < n; k++) {
        free(nv[k]);
        free(nr[k]);
    }
    free(nv);
    free(nr);
    tree_done(&t);
    return -1;
}

void state_rebuild_allocators(lr_state *s)
{
    state_rebuild_pos_indexes(s);          /* sorted by position */
    for (unsigned d = 0; d < s->drive_count; d++) {
        lr_pos_allocator *pa = &s->drives[d].pos_alloc;
        uint32_t high = pa->next_free;

        if (s->pos_index_bad[d]) {
            /* Out of memory: the gaps cannot be worked out.  The allocator
             * keeps what it has (at load: only the high-water mark, which
             * covers every file), so no position is handed out twice; gaps
             * are reused once a rebuild succeeds. */
            fprintf(stderr, "liveraid: drive '%s': free positions not "
                            "recomputed (out of memory)\n", s->drives[d].name);
            continue;
        }
        const lr_pos_entry *idx = s->pos_index[d];
        uint32_t            n   = s->pos_index_count[d];

        for (uint32_t i = 0; i < n; i++)
            if (idx[i].pos_start + idx[i].block_count > high)
                high = idx[i].pos_start + idx[i].block_count;

        /* Start from "everything below the mark is in use", then free the
         * gaps between files.  A gap that runs up to the mark lowers it. */
        pa->ext_count = 0;
        pa->next_free = high;

        uint32_t cursor = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (idx[i].pos_start > cursor)
                free_positions(pa, cursor, idx[i].pos_start - cursor);
            uint32_t end = idx[i].pos_start + idx[i].block_count;
            if (end > cursor)
                cursor = end;
        }
        if (high > cursor)
            free_positions(pa, cursor, high - cursor);
    }
}

int state_add_recover_dirty(lr_state *s, uint32_t start, uint32_t count,
                            unsigned drive)
{
    if (count == 0)
        return 0;
    if (s->recover_dirty_count == s->recover_dirty_cap) {
        unsigned ncap = s->recover_dirty_cap ? s->recover_dirty_cap * 2 : 64;
        lr_dirty_range *n = realloc(s->recover_dirty, ncap * sizeof(*n));
        if (!n)
            return -1;
        s->recover_dirty     = n;
        s->recover_dirty_cap = ncap;
    }
    s->recover_dirty[s->recover_dirty_count].start = start;
    s->recover_dirty[s->recover_dirty_count].count = count;
    s->recover_dirty[s->recover_dirty_count].drive = drive;
    s->recover_dirty_count++;
    return 0;
}

int state_file_grow(lr_state *s, lr_file *f, uint64_t new_blocks,
                    uint32_t *dstart, uint32_t *dcount,
                    uint32_t *ostart, uint32_t *ocount)
{
    lr_pos_allocator *pa    = &s->drives[f->drive_idx].pos_alloc;
    uint32_t          old   = f->block_count;
    uint32_t          start = f->parity_pos_start;

    *ocount = 0;
    if (new_blocks > LR_MAX_FILE_BLOCKS)
        return -EFBIG;
    uint32_t nb = (uint32_t)new_blocks;

    if (old == 0) {
        uint32_t pos = alloc_positions(pa, nb);
        if (pos == UINT32_MAX)
            return -ENOSPC;
        f->parity_pos_start = pos;
        *dstart = pos;
        *dcount = nb;
    } else if (alloc_take(pa, start + old, nb - old) == 0) {
        *dstart = start + old;
        *dcount = nb - old;
    } else {
        /* Relocating.  Freeing first lets the new range reuse the old one
         * (with the free positions around it). */
        free_positions(pa, start, old);
        uint32_t pos = alloc_positions(pa, nb);
        if (pos == UINT32_MAX) {
            /* Just freed, so free: take the old range back. */
            if (alloc_take(pa, start, old) != 0)
                fprintf(stderr, "liveraid: %s: positions %u-%u could not be "
                                "taken back\n", f->vpath, start, start + old - 1);
            return -ENOSPC;
        }
        *ostart = start;
        *ocount = old;
        f->parity_pos_start = pos;
        *dstart = pos;
        *dcount = nb;
    }
    f->block_count = nb;
    state_index_update(s, f, start, old);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Inode numbers                                                       */
/* ------------------------------------------------------------------ */

uint64_t state_implicit_ino(const char *vpath)
{
    /* FNV-1a over the path, then a 64-bit finaliser (splitmix64) so that
     * paths differing only at the end spread over the whole range. */
    uint64_t h = 14695981039346656037ull;
    for (const unsigned char *c = (const unsigned char *)vpath; *c; c++)
        h = (h ^ *c) * 1099511628211ull;
    h ^= h >> 30;  h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;  h *= 0x94d049bb133111ebull;
    h ^= h >> 31;
    return LR_INO_IMPLICIT | (h & (LR_INO_IMPLICIT - 1));
}

typedef struct {
    uint64_t  ino;
    uint64_t *slot;     /* where the record keeps it */
    size_t    order;    /* place in the lists: the first keeps a number */
} ino_ref;

static int ino_ref_cmp(const void *a, const void *b)
{
    const ino_ref *x = a, *y = b;
    if (x->ino != y->ino)
        return x->ino < y->ino ? -1 : 1;
    return x->order < y->order ? -1 : x->order > y->order;
}

int state_check_inos(lr_state *s)
{
    size_t n = (size_t)s->file_list.count + s->dir_list.count +
               s->symlink_list.count;
    if (n == 0)
        return 0;
    ino_ref *v = malloc(n * sizeof(*v));
    if (!v)
        return -1;

    size_t k = 0;
    lr_list_node *node;
    for (node = lr_list_head(&s->file_list); node; node = node->next, k++)
        v[k] = (ino_ref){ ((lr_file *)node->data)->ino,
                          &((lr_file *)node->data)->ino, k };
    for (node = lr_list_head(&s->dir_list); node; node = node->next, k++)
        v[k] = (ino_ref){ ((lr_dir *)node->data)->ino,
                          &((lr_dir *)node->data)->ino, k };
    for (node = lr_list_head(&s->symlink_list); node; node = node->next, k++)
        v[k] = (ino_ref){ ((lr_symlink *)node->data)->ino,
                          &((lr_symlink *)node->data)->ino, k };
    qsort(v, n, sizeof(*v), ino_ref_cmp);

    /* Past every number held, so that a new one is nobody's. */
    for (k = 0; k < n; k++)
        if (v[k].ino < LR_INO_IMPLICIT && v[k].ino >= s->next_ino)
            s->next_ino = v[k].ino + 1;

    int renumbered = 0;
    for (k = 0; k < n; k++) {
        int bad = v[k].ino <= LR_INO_ROOT || v[k].ino >= LR_INO_IMPLICIT ||
                  (k > 0 && v[k].ino == v[k - 1].ino);
        if (bad) {
            *v[k].slot = s->next_ino++;
            renumbered++;
        }
    }
    free(v);
    return renumbered;
}

/* ------------------------------------------------------------------ */
/* Directories to remove from drives that are back                     */
/* ------------------------------------------------------------------ */

int state_add_gone(lr_state *s, const char *vpath, unsigned d)
{
    for (unsigned i = 0; i < s->gone_count; i++)
        if (s->gone[i].drive == d && strcmp(s->gone[i].vpath, vpath) == 0)
            return 0;
    if (s->gone_count == s->gone_cap) {
        unsigned nc = s->gone_cap ? s->gone_cap * 2 : 8;
        lr_gone *g = realloc(s->gone, nc * sizeof(*g));
        if (!g)
            return -1;
        s->gone     = g;
        s->gone_cap = nc;
    }
    char *v = strdup(vpath);
    if (!v)
        return -1;
    s->gone[s->gone_count].vpath = v;
    s->gone[s->gone_count].drive = d;
    s->gone_count++;
    return 0;
}

void state_drop_gone(lr_state *s, unsigned i)
{
    free(s->gone[i].vpath);
    s->gone[i] = s->gone[--s->gone_count];
}
