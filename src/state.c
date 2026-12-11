#define _GNU_SOURCE   /* pthread_rwlockattr_setkind_np */
#include "state.h"
#include "drive.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include <sys/statvfs.h>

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

    s->lock_fd = -1;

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
        free(node->data);
        node = next;
    }
    lr_hash_done(&s->file_table);

    /* Free all dir records */
    node = lr_list_head(&s->dir_list);
    while (node) {
        lr_list_node *next = node->next;
        free(node->data);
        node = next;
    }
    lr_hash_done(&s->dir_table);

    /* Free all symlink records */
    node = lr_list_head(&s->symlink_list);
    while (node) {
        lr_list_node *next = node->next;
        free(node->data);
        node = next;
    }
    lr_hash_done(&s->symlink_table);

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

void state_insert_file(lr_state *s, lr_file *f)
{
    uint32_t h = lr_hash_string(f->vpath);
    lr_hash_insert(&s->file_table, &f->vpath_node, f, h);
    lr_list_insert_tail(&s->file_list, &f->list_node, f);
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

lr_file *state_remove_file(lr_state *s, const char *vpath)
{
    lr_file *f = state_find_file(s, vpath);
    if (!f)
        return NULL;
    lr_hash_remove(&s->file_table, &f->vpath_node);
    lr_list_remove(&s->file_list, &f->list_node);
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
    uint32_t h = lr_hash_string(d->vpath);
    lr_hash_insert(&s->dir_table, &d->vpath_node, d, h);
    lr_list_insert_tail(&s->dir_list, &d->list_node, d);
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
    uint32_t h = lr_hash_string(sl->vpath);
    lr_hash_insert(&s->symlink_table, &sl->vpath_node, sl, h);
    lr_list_insert_tail(&s->symlink_list, &sl->list_node, sl);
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
    return sl;
}

unsigned state_pick_drive(lr_state *s)
{
    return state_pick_drive_except(s, NULL);
}

unsigned state_pick_drive_except(lr_state *s, const unsigned char *skip)
{
    unsigned i, best = UINT32_MAX;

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
            if (statvfs(s->drives[i].dir, &sv) != 0 || (sv.f_flag & ST_RDONLY))
                usable[i] = 0;
            else
                free_bytes[i] = (uint64_t)sv.f_bavail * sv.f_frsize;
        }
        nusable += usable[i];
    }
    if (nusable == 0)
        return UINT32_MAX;

    /* Drives below the free-space floor take new files only when every
     * drive is below it; then the one with the most space left does. */
    int      ok[LR_DRIVE_MAX];
    unsigned nok = 0;
    uint64_t floor = s->cfg.min_free_bytes;
    if (floor < s->cfg.block_size)
        floor = s->cfg.block_size;
    for (i = 0; i < s->drive_count; i++) {
        ok[i] = usable[i] && free_bytes[i] >= floor;
        nok  += ok[i];
    }
    if (nok == 0) {
        uint64_t most = 0;
        for (i = 0; i < s->drive_count; i++)
            if (usable[i] && (best == UINT32_MAX || free_bytes[i] > most)) {
                most = free_bytes[i];
                best = i;
            }
        return best;
    }

    if (s->cfg.placement_policy == LR_PLACE_ROUNDROBIN) {
        for (;;) {
            unsigned idx = s->rr_next % s->drive_count;
            s->rr_next++;
            if (ok[idx])
                return idx;
        }
    }

    if (s->cfg.placement_policy == LR_PLACE_LFS) {
        /* Least free space above the floor: fill the fullest drive first. */
        uint64_t least = UINT64_MAX;
        for (i = 0; i < s->drive_count; i++)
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
    for (i = 0; i < s->drive_count; i++)
        weight[i] = ok[i] ? free_bytes[i] / (1 + s->drives[i].writers) : 0;

    if (s->cfg.placement_policy == LR_PLACE_PFRD) {
        /* Probabilistic: each drive's selection probability is proportional
         * to its weight. */
        pthread_once(&s_rng_once, s_seed_rng);
        uint64_t total = 0;
        for (i = 0; i < s->drive_count; i++)
            total += weight[i];
        uint64_t threshold = (uint64_t)(
            (double)random() / ((double)RAND_MAX + 1.0) * (double)total);
        uint64_t accum = 0;
        for (i = 0; i < s->drive_count; i++) {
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
    for (i = 0; i < s->drive_count; i++)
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

void state_rename_tree(lr_state *s, const char *from, const char *to)
{
    size_t from_len = strlen(from);
    char   new_vpath[PATH_MAX];
    lr_list_node *node;

    node = lr_list_head(&s->file_list);
    while (node) {
        lr_file *file = (lr_file *)node->data;
        node = node->next;
        if (!in_tree(file->vpath, from, from_len))
            continue;
        lr_hash_remove(&s->file_table, &file->vpath_node);
        snprintf(new_vpath, sizeof(new_vpath), "%s%s", to, file->vpath + from_len);
        snprintf(file->vpath, sizeof(file->vpath), "%s", new_vpath);
        const char *rel = file->vpath[0] == '/' ? file->vpath + 1 : file->vpath;
        snprintf(file->real_path, sizeof(file->real_path), "%s%s",
                 s->drives[file->drive_idx].dir, rel);
        lr_hash_insert(&s->file_table, &file->vpath_node, file,
                       lr_hash_string(file->vpath));
    }

    node = lr_list_head(&s->dir_list);
    while (node) {
        lr_dir *dir = (lr_dir *)node->data;
        node = node->next;
        if (!in_tree(dir->vpath, from, from_len))
            continue;
        lr_hash_remove(&s->dir_table, &dir->vpath_node);
        snprintf(new_vpath, sizeof(new_vpath), "%s%s", to, dir->vpath + from_len);
        snprintf(dir->vpath, sizeof(dir->vpath), "%s", new_vpath);
        lr_hash_insert(&s->dir_table, &dir->vpath_node, dir,
                       lr_hash_string(dir->vpath));
    }

    node = lr_list_head(&s->symlink_list);
    while (node) {
        lr_symlink *sl = (lr_symlink *)node->data;
        node = node->next;
        if (!in_tree(sl->vpath, from, from_len))
            continue;
        lr_hash_remove(&s->symlink_table, &sl->vpath_node);
        snprintf(new_vpath, sizeof(new_vpath), "%s%s", to, sl->vpath + from_len);
        snprintf(sl->vpath, sizeof(sl->vpath), "%s", new_vpath);
        lr_hash_insert(&s->symlink_table, &sl->vpath_node, sl,
                       lr_hash_string(sl->vpath));
    }
}

void state_rebuild_allocators(lr_state *s)
{
    for (unsigned d = 0; d < s->drive_count; d++) {
        lr_pos_allocator *pa = &s->drives[d].pos_alloc;
        uint32_t high = pa->next_free;

        state_rebuild_pos_index(s, d);     /* sorted by position */
        if (s->pos_index_bad[d]) {
            /* Out of memory: the gaps cannot be worked out.  The allocator
             * keeps what the content file said. */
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

int state_add_recover_dirty(lr_state *s, uint32_t start, uint32_t count)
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
