#include "test_harness.h"
#include "state.h"
#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Build a minimal config for state_init.  Uses roundrobin so drive-selection
 * tests never need real directories for statvfs. */
static void make_config(lr_config *cfg, unsigned drive_count)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->block_size       = 65536;
    cfg->placement_policy = LR_PLACE_ROUNDROBIN;
    cfg->parity_threads   = 1;
    for (unsigned i = 0; i < drive_count && i < LR_DRIVE_MAX; i++) {
        snprintf(cfg->drives[i].name, 64,       "d%u", i);
        snprintf(cfg->drives[i].dir,  PATH_MAX, "/tmp/lr_test_drive%u", i);
    }
    cfg->drive_count = drive_count;
    snprintf(cfg->content_paths[0], PATH_MAX, "/tmp/lr_test.content");
    cfg->content_count = 1;
    snprintf(cfg->mountpoint, PATH_MAX, "/tmp/lr_test_mount");
}

static lr_file *make_file(const char *vpath, unsigned drive_idx,
                           uint32_t pos_start, uint32_t block_count)
{
    lr_file *f = calloc(1, sizeof(lr_file));
    char real[PATH_MAX + 16];
    snprintf(real, sizeof(real), "/tmp/real%s", vpath);
    f->vpath     = strdup(vpath);
    f->real_path = strdup(real);
    f->drive_idx        = drive_idx;
    f->parity_pos_start = pos_start;
    f->block_count      = block_count;
    f->mode             = S_IFREG | 0644;
    return f;
}

/* ------------------------------------------------------------------ */

static void test_init_done(void)
{
    lr_config cfg;
    make_config(&cfg, 2);
    lr_state s;
    ASSERT_INT_EQ(state_init(&s, &cfg), 0);
    ASSERT_INT_EQ(s.drive_count, 2);
    ASSERT_STR_EQ(s.drives[0].name, "d0");
    ASSERT_STR_EQ(s.drives[1].name, "d1");
    /* Drive dirs must end with '/'. */
    size_t len = strlen(s.drives[0].dir);
    ASSERT(len > 0 && s.drives[0].dir[len - 1] == '/');
    state_done(&s);
}

static void test_file_insert_find(void)
{
    lr_config cfg; make_config(&cfg, 1);
    lr_state s;    state_init(&s, &cfg);
    lr_file *f = make_file("/foo.txt", 0, 0, 2);
    state_insert_file(&s, f);
    ASSERT_INT_EQ(s.file_list.count, 1);
    lr_file *found = state_find_file(&s, "/foo.txt");
    ASSERT(found == f);
    state_done(&s);
}

static void test_file_not_found(void)
{
    lr_config cfg; make_config(&cfg, 1);
    lr_state s;    state_init(&s, &cfg);
    ASSERT(state_find_file(&s, "/no_such_file") == NULL);
    state_done(&s);
}

static void test_file_remove(void)
{
    lr_config cfg; make_config(&cfg, 1);
    lr_state s;    state_init(&s, &cfg);
    lr_file *f = make_file("/bar.txt", 0, 0, 1);
    state_insert_file(&s, f);
    lr_file *removed = state_remove_file(&s, "/bar.txt");
    ASSERT(removed == f);
    ASSERT_INT_EQ(s.file_list.count, 0);
    ASSERT(state_find_file(&s, "/bar.txt") == NULL);
    lr_file_free(removed);
    state_done(&s);
}

static void test_multiple_files(void)
{
    lr_config cfg; make_config(&cfg, 1);
    lr_state s;    state_init(&s, &cfg);
    lr_file *f1 = make_file("/a.txt", 0, 0,  1);
    lr_file *f2 = make_file("/b.txt", 0, 1,  2);
    lr_file *f3 = make_file("/c.txt", 0, 3,  3);
    state_insert_file(&s, f1);
    state_insert_file(&s, f2);
    state_insert_file(&s, f3);
    ASSERT_INT_EQ(s.file_list.count, 3);
    ASSERT(state_find_file(&s, "/a.txt") == f1);
    ASSERT(state_find_file(&s, "/b.txt") == f2);
    ASSERT(state_find_file(&s, "/c.txt") == f3);
    state_done(&s);
}

static void test_dir_insert_find_remove(void)
{
    lr_config cfg; make_config(&cfg, 1);
    lr_state s;    state_init(&s, &cfg);
    lr_dir *d = lr_dir_new("/movies");
    d->mode = S_IFDIR | 0755;
    state_insert_dir(&s, d);
    lr_dir *found = state_find_dir(&s, "/movies");
    ASSERT(found == d);
    lr_dir *removed = state_remove_dir(&s, "/movies");
    ASSERT(removed == d);
    ASSERT(state_find_dir(&s, "/movies") == NULL);
    lr_dir_free(removed);
    state_done(&s);
}

/* blocks_for_size: ceiling(size/block_size), 0 for size=0. */
static void test_blocks_for_size(void)
{
    ASSERT_INT_EQ(blocks_for_size(      0, 65536), 0);
    ASSERT_INT_EQ(blocks_for_size(      1, 65536), 1);
    ASSERT_INT_EQ(blocks_for_size(  65536, 65536), 1);
    ASSERT_INT_EQ(blocks_for_size(  65537, 65536), 2);
    ASSERT_INT_EQ(blocks_for_size( 131072, 65536), 2);
    ASSERT_INT_EQ(blocks_for_size( 131073, 65536), 3);
}

static void test_pos_index_rebuild_and_search(void)
{
    lr_config cfg; make_config(&cfg, 1);
    lr_state s;    state_init(&s, &cfg);

    /* Three files on drive 0 with disjoint, out-of-order position ranges. */
    lr_file *f1 = make_file("/a", 0, 10, 3); /* [10,13) */
    lr_file *f2 = make_file("/b", 0,  0, 5); /* [0,5)   */
    lr_file *f3 = make_file("/c", 0, 20, 2); /* [20,22) */
    state_insert_file(&s, f1);
    state_insert_file(&s, f2);
    state_insert_file(&s, f3);
    state_rebuild_pos_index(&s, 0);
    ASSERT_INT_EQ(s.pos_index_count[0], 3);

    /* Hits inside each range. */
    ASSERT(state_find_file_at_pos(&s, 0,  0) == f2);
    ASSERT(state_find_file_at_pos(&s, 0,  4) == f2);
    ASSERT(state_find_file_at_pos(&s, 0, 10) == f1);
    ASSERT(state_find_file_at_pos(&s, 0, 12) == f1);
    ASSERT(state_find_file_at_pos(&s, 0, 20) == f3);
    ASSERT(state_find_file_at_pos(&s, 0, 21) == f3);
    /* Gaps between ranges return NULL. */
    ASSERT(state_find_file_at_pos(&s, 0,  5) == NULL);
    ASSERT(state_find_file_at_pos(&s, 0, 13) == NULL);
    ASSERT(state_find_file_at_pos(&s, 0, 99) == NULL);

    state_done(&s);
}

/* A file with no blocks keeps whatever parity_pos_start it last had.  Such
 * a file must not hide the file that now owns those positions. */
static void test_pos_index_ignores_empty_files(void)
{
    lr_config cfg; make_config(&cfg, 1);
    lr_state s;    state_init(&s, &cfg);

    lr_file *big   = make_file("/big",   0, 0, 6);  /* [0,6)             */
    lr_file *empty = make_file("/empty", 0, 3, 0);  /* truncated, was at 3 */
    lr_file *same  = make_file("/same",  0, 0, 0);  /* truncated, was at 0 */
    lr_file *last  = make_file("/last",  0, 6, 1);  /* [6,7)             */
    state_insert_file(&s, big);
    state_insert_file(&s, empty);
    state_insert_file(&s, same);
    state_insert_file(&s, last);
    state_rebuild_pos_index(&s, 0);
    ASSERT_INT_EQ(s.pos_index_count[0], 2);

    for (uint32_t pos = 0; pos < 6; pos++)
        ASSERT(state_find_file_at_pos(&s, 0, pos) == big);
    ASSERT(state_find_file_at_pos(&s, 0, 6) == last);
    ASSERT(state_find_file_at_pos(&s, 0, 7) == NULL);

    /* Only empty files on the drive: an empty index. */
    state_remove_file(&s, "/big");
    state_remove_file(&s, "/last");
    state_rebuild_pos_index(&s, 0);
    ASSERT_INT_EQ(s.pos_index_count[0], 0);
    ASSERT(state_find_file_at_pos(&s, 0, 3) == NULL);

    lr_file_free(big); lr_file_free(last);
    state_done(&s);
}

/* Round-robin policy cycles through drives deterministically. */
static void make_drive_dirs(const lr_config *cfg)
{
    for (unsigned i = 0; i < cfg->drive_count; i++)
        mkdir(cfg->drives[i].dir, 0700);
}

static void test_pick_drive_roundrobin(void)
{
    lr_config cfg;
    make_config(&cfg, 3);
    make_drive_dirs(&cfg);
    cfg.placement_policy = LR_PLACE_ROUNDROBIN;
    cfg.min_free_bytes   = 0;
    lr_state s; state_init(&s, &cfg);
    ASSERT_INT_EQ(state_pick_drive(&s), 0);
    ASSERT_INT_EQ(state_pick_drive(&s), 1);
    ASSERT_INT_EQ(state_pick_drive(&s), 2);
    ASSERT_INT_EQ(state_pick_drive(&s), 0);
    state_done(&s);
}

/* Drives the caller has tried, and drives whose directory cannot be seen,
 * are passed over; with every drive below the free-space floor the one with
 * the most space still takes the file. */
static void test_pick_drive_except(void)
{
    lr_config cfg;
    make_config(&cfg, 3);
    make_drive_dirs(&cfg);
    snprintf(cfg.drives[2].dir, PATH_MAX, "/tmp/lr_test_no_such_drive");
    cfg.placement_policy = LR_PLACE_ROUNDROBIN;
    cfg.min_free_bytes   = 0;
    lr_state s; state_init(&s, &cfg);
    unsigned char skip[LR_DRIVE_MAX] = { 0 };
    skip[0] = 1;
    ASSERT_INT_EQ(state_pick_drive_except(&s, skip), 1);
    ASSERT_INT_EQ(state_pick_drive_except(&s, skip), 1);
    skip[1] = 1;
    ASSERT_INT_EQ(state_pick_drive_except(&s, skip), UINT32_MAX);
    state_done(&s);

    cfg.min_free_bytes = UINT64_MAX / 2;    /* every drive below it */
    state_init(&s, &cfg);
    unsigned d = state_pick_drive(&s);
    ASSERT(d == 0 || d == 1);
    state_done(&s);
}

/* The position index follows files as their ranges change, without a
 * rebuild; with the index marked bad, lookups scan the file list. */
/* The directory index against a walk of every record, through random
 * inserts, removes and subtree renames of files, directory records and
 * symlinks. */
static const char *dpaths[] = {
    "/a", "/b", "/a/x", "/a/y", "/a/x/1", "/a/x/2", "/b/z", "/b/z/q",
    "/c/d/e/f", "/c/d/g", "/c", "/a/x/1/deep",
};
#define NDP (sizeof(dpaths) / sizeof(dpaths[0]))

static int below_scan(lr_state *s, const char *dir)
{
    size_t n = strlen(dir);
    int root = strcmp(dir, "/") == 0;
    for (int w = 0; w < 3; w++) {
        lr_list_node *node = lr_list_head(w == 0 ? &s->file_list :
                                          w == 1 ? &s->dir_list :
                                                   &s->symlink_list);
        for (; node; node = node->next) {
            const char *v = w == 0 ? ((lr_file *)node->data)->vpath :
                            w == 1 ? ((lr_dir *)node->data)->vpath :
                                     ((lr_symlink *)node->data)->vpath;
            if (root ? v[1] != '\0'
                     : strncmp(v, dir, n) == 0 && v[n] == '/')
                return 1;
        }
    }
    return 0;
}

typedef struct { char names[64][32]; int n; } child_set;

static int collect_child(const char *name, void *arg)
{
    child_set *c = (child_set *)arg;
    for (int i = 0; i < c->n; i++)
        if (strcmp(c->names[i], name) == 0)
            return 1;               /* a duplicate: the test fails below */
    if (c->n < 64)
        snprintf(c->names[c->n++], 32, "%s", name);
    return 0;
}

/* Does some record lie at or below dir/name? */
static int child_scan(lr_state *s, const char *dir, const char *name)
{
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s", strcmp(dir, "/") ? dir : "", name);
    if (state_find_file(s, p) || state_find_dir(s, p) || state_find_symlink(s, p))
        return 1;
    return below_scan(s, p);
}

static void check_index(lr_state *s)
{
    const char *dirs[NDP + 1];
    dirs[0] = "/";
    for (unsigned i = 0; i < NDP; i++)
        dirs[i + 1] = dpaths[i];
    for (unsigned i = 0; i <= NDP; i++) {
        ASSERT_INT_EQ(state_dir_below(s, dirs[i]), below_scan(s, dirs[i]));
        child_set c;
        c.n = 0;
        ASSERT_INT_EQ(state_dir_children(s, dirs[i], collect_child, &c), 0);
        for (int k = 0; k < c.n; k++)
            ASSERT(child_scan(s, dirs[i], c.names[k]));
        /* and every child that has records is listed */
        static const char *cand[] = { "a", "b", "c", "d", "e", "f", "g", "q",
                                      "x", "y", "z", "1", "2", "deep" };
        int want = 0;
        for (unsigned k = 0; k < sizeof(cand) / sizeof(cand[0]); k++)
            want += child_scan(s, dirs[i], cand[k]);
        ASSERT_INT_EQ(c.n, want);
    }
}

static void test_dir_index(void)
{
    lr_config cfg; make_config(&cfg, 1);
    lr_state s;    state_init(&s, &cfg);
    srand(7);
    for (int step = 0; step < 3000; step++) {
        const char *p = dpaths[rand() % NDP];
        int kind = rand() % 3;
        int op   = rand() % 5;
        int there = state_find_file(&s, p) || state_find_dir(&s, p) ||
                    state_find_symlink(&s, p);
        if (op <= 1 && !there) {
            if (kind == 0) {
                state_insert_file(&s, make_file(p, 0, 0, 0));
            } else if (kind == 1) {
                state_insert_dir(&s, lr_dir_new(p));
            } else {
                state_insert_symlink(&s, lr_symlink_new(p, "t"));
            }
        } else if (op <= 3 && there) {
            lr_file_free(state_remove_file(&s, p));
            lr_dir_free(state_remove_dir(&s, p));
            lr_symlink_free(state_remove_symlink(&s, p));
        } else if (op == 4) {
            /* rename a subtree to a name nothing is at or below */
            const char *to = dpaths[rand() % NDP];
            if (strcmp(p, to) != 0 && !state_find_file(&s, to) &&
                !state_find_dir(&s, to) && !state_find_symlink(&s, to) &&
                !below_scan(&s, to) &&
                strncmp(to, p, strlen(p)) != 0 && strncmp(p, to, strlen(to)) != 0) {
                lr_file *f = state_find_file(&s, p);
                lr_symlink *sl = state_find_symlink(&s, p);
                if (f) {
                    state_unlink_file(&s, f);
                    ASSERT_INT_EQ(lr_file_set_path(&s, f, to), 0);
                    state_insert_file(&s, f);
                } else if (sl) {
                    state_move_symlink(&s, sl, strdup(to));
                } else {
                    ASSERT_INT_EQ(state_rename_tree(&s, p, to), 0);
                }
            }
        }
        if (step % 10 == 0)
            check_index(&s);
    }
    check_index(&s);
    ASSERT_INT_EQ(s.dindex_bad, 0);
    state_done(&s);
}

/* Records own their paths: the constructors make a file's real path from
 * its drive and vpath, and a subtree rename gives every record below the
 * source a new vpath (and files a new real path) without touching names
 * that only share a prefix. */
static void test_record_paths(void)
{
    lr_config cfg; make_config(&cfg, 2);
    lr_state s;    state_init(&s, &cfg);

    lr_file *a = lr_file_new(&s, 1, "/a/x.bin");
    ASSERT(a != NULL);
    ASSERT_STR_EQ(a->vpath, "/a/x.bin");
    ASSERT_STR_EQ(a->real_path, "/tmp/lr_test_drive1/a/x.bin");
    state_insert_file(&s, a);

    char longname[3000];
    memset(longname, 'n', sizeof(longname));
    longname[0] = '/'; longname[1] = 'a'; longname[2] = '/';
    longname[sizeof(longname) - 1] = '\0';
    lr_file *b = lr_file_new(&s, 0, longname);
    ASSERT(b != NULL && strlen(b->vpath) == sizeof(longname) - 1);
    state_insert_file(&s, b);
    state_insert_file(&s, lr_file_new(&s, 0, "/ab"));
    state_insert_dir(&s, lr_dir_new("/a/sub"));
    state_insert_symlink(&s, lr_symlink_new("/a/l", "x.bin"));

    ASSERT_INT_EQ(state_rename_tree(&s, "/a", "/zz/top"), 0);
    ASSERT(state_find_file(&s, "/a/x.bin") == NULL);
    ASSERT(state_find_file(&s, "/zz/top/x.bin") == a);
    ASSERT_STR_EQ(a->real_path, "/tmp/lr_test_drive1/zz/top/x.bin");
    ASSERT(state_find_dir(&s, "/zz/top/sub") != NULL);
    ASSERT(state_find_symlink(&s, "/zz/top/l") != NULL);
    ASSERT(state_find_file(&s, "/ab") != NULL);         /* not under /a */
    ASSERT_INT_EQ((int)strlen(b->vpath), (int)sizeof(longname) - 1 + 5);   /* "/a" -> "/zz/top" */
    ASSERT(strncmp(b->real_path, "/tmp/lr_test_drive0/zz/top/nnn", 30) == 0);

    /* Nothing below the source: nothing changes. */
    ASSERT_INT_EQ(state_rename_tree(&s, "/none", "/other"), 0);
    ASSERT_INT_EQ(s.file_list.count, 3);

    /* lr_file_set_path on a record out of the tables. */
    state_unlink_file(&s, a);
    ASSERT_INT_EQ(lr_file_set_path(&s, a, "/moved"), 0);
    ASSERT_STR_EQ(a->real_path, "/tmp/lr_test_drive1/moved");
    state_insert_file(&s, a);
    ASSERT(state_find_file(&s, "/moved") == a);
    state_done(&s);
}

static void test_index_incremental(void)
{
    lr_config cfg; make_config(&cfg, 1);
    lr_state s; state_init(&s, &cfg);
    lr_file *a = make_file("/a", 0, 0, 2);
    lr_file *b = make_file("/b", 0, 10, 3);
    lr_file *c = make_file("/c", 0, 0, 0);
    state_insert_file(&s, a); state_index_update(&s, a, 0, 0);
    state_insert_file(&s, b); state_index_update(&s, b, 0, 0);
    state_insert_file(&s, c); state_index_update(&s, c, 0, 0);
    ASSERT_INT_EQ(s.pos_index_count[0], 2);            /* c has no blocks */
    ASSERT(state_find_file_at_pos(&s, 0, 1) == a);
    ASSERT(state_find_file_at_pos(&s, 0, 12) == b);
    ASSERT(state_find_file_at_pos(&s, 0, 5) == NULL);

    a->block_count = 4;                                 /* grows in place */
    state_index_update(&s, a, 0, 2);
    ASSERT(state_find_file_at_pos(&s, 0, 3) == a);

    b->parity_pos_start = 20;                           /* moves */
    state_index_update(&s, b, 10, 3);
    ASSERT(state_find_file_at_pos(&s, 0, 12) == NULL);
    ASSERT(state_find_file_at_pos(&s, 0, 21) == b);

    c->parity_pos_start = 5; c->block_count = 2;        /* gets blocks */
    state_index_update(&s, c, 0, 0);
    ASSERT_INT_EQ(s.pos_index_count[0], 3);
    ASSERT(s.pos_index[0][1].file == c);                /* kept sorted */

    state_remove_file(&s, "/a");
    state_index_remove(&s, a);
    ASSERT(state_find_file_at_pos(&s, 0, 1) == NULL);
    ASSERT_INT_EQ(s.pos_index_count[0], 2);
    lr_file_free(a);

    s.pos_index_bad[0] = 1;                             /* as after OOM */
    ASSERT(state_find_file_at_pos(&s, 0, 6) == c);
    ASSERT(state_find_file_at_pos(&s, 0, 22) == b);
    b->block_count = 4;
    state_index_update(&s, b, 20, 3);                   /* rebuilds */
    ASSERT_INT_EQ(s.pos_index_bad[0], 0);
    ASSERT(state_find_file_at_pos(&s, 0, 23) == b);
    state_done(&s);
}

int main(void)
{
    printf("test_state\n");
    RUN(test_init_done);
    RUN(test_file_insert_find);
    RUN(test_file_not_found);
    RUN(test_file_remove);
    RUN(test_multiple_files);
    RUN(test_dir_insert_find_remove);
    RUN(test_blocks_for_size);
    RUN(test_pos_index_rebuild_and_search);
    RUN(test_pos_index_ignores_empty_files);
    RUN(test_pick_drive_roundrobin);
    RUN(test_pick_drive_except);
    RUN(test_index_incremental);
    RUN(test_dir_index);
    RUN(test_record_paths);
    REPORT();
}
