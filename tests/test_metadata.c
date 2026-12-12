#include "test_harness.h"
#include "metadata.h"
#include "state.h"
#include "config.h"
#include "alloc.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdint.h>

static char CONTENT_PATH[512];               /* set in main (test_path) */

static void make_config(lr_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->block_size       = 65536;
    cfg->placement_policy = LR_PLACE_ROUNDROBIN;
    cfg->parity_threads   = 1;
    snprintf(cfg->drives[0].name, 64,       "d0");
    snprintf(cfg->drives[0].dir,  PATH_MAX, "/tmp");
    cfg->drive_count = 1;
    snprintf(cfg->content_paths[0], PATH_MAX, "%s", CONTENT_PATH);
    cfg->content_count = 1;
    snprintf(cfg->mountpoint, PATH_MAX, "/tmp/lr_test_mount");
}

static char CONTENT_PATH2[512];

static void cleanup(void) { unlink(CONTENT_PATH); unlink(CONTENT_PATH2); }

/* CRC-32 as the content file footer uses it (IEEE, reflected). */
static uint32_t crc32_of(const char *p, size_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= (unsigned char)p[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return crc ^ 0xFFFFFFFFu;
}

/* Write a hand-made content file without the magic first line: body plus
 * a matching footer. */
static void write_raw_content(const char *path, const char *body)
{
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fputs(body, f);
    fprintf(f, "# crc32: %08X\n", crc32_of(body, strlen(body)));
    fclose(f);
}

/* The same, with the `# liveraid content` line in front. */
static void write_content(const char *path, const char *body)
{
    size_t n = strlen(body) + 32;
    char *all = malloc(n);
    if (!all) { perror("malloc"); exit(1); }
    snprintf(all, n, "# liveraid content\n%s", body);
    write_raw_content(path, all);
    free(all);
}

/* Read a whole file into a malloc'd, NUL-terminated buffer. */
static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char *buf = malloc(1 << 20);
    *len = fread(buf, 1, (1 << 20) - 1, f);
    buf[*len] = '\0';
    fclose(f);
    return buf;
}

static void spit(const char *path, const char *buf, size_t len)
{
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fwrite(buf, 1, len, f);
    fclose(f);
}

static lr_file *mkfile(const char *vpath, uint32_t pos, uint32_t blocks)
{
    lr_file *f = calloc(1, sizeof(lr_file));
    char real[PATH_MAX + 8];
    snprintf(real, sizeof(real), "/tmp%s", vpath);
    f->vpath     = strdup(vpath);
    f->real_path = strdup(real);
    f->size             = (int64_t)blocks * 65536;
    f->parity_pos_start = pos;
    f->block_count      = blocks;
    f->mode             = S_IFREG | 0644;
    return f;
}

/* ------------------------------------------------------------------ */

/* No content file present → fresh start, empty state. */
static void test_fresh_start_no_file(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    ASSERT_INT_EQ(s.file_list.count, 0);
    ASSERT_INT_EQ(s.drives[0].pos_alloc.next_free, 0);
    state_done(&s);
}

/* Save a file and reload it; verify all 11 record fields survive. */
static void test_roundtrip_file(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        lr_file *f = calloc(1, sizeof(lr_file));
        f->vpath     = strdup("/foo.mkv");
        f->real_path = strdup("/tmp/foo.mkv");
        f->drive_idx        = 0;
        f->size             = 65536;
        f->parity_pos_start = 0;
        f->block_count      = 1;
        f->mtime_sec        = 1234567890;
        f->mtime_nsec       = 123456789;
        f->mode             = S_IFREG | 0644;
        f->uid              = 1001;
        f->gid              = 1002;
        state_insert_file(&s, f);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* The saved file starts with the magic line, and its footer is the
     * CRC-32 of everything before it (worked out here independently). */
    {
        size_t len = 0;
        char *buf = slurp(CONTENT_PATH, &len);
        ASSERT(buf != NULL);
        ASSERT(strncmp(buf, "# liveraid content\n", 19) == 0);
        char *foot = strstr(buf, "# crc32: ");
        ASSERT(foot != NULL);
        unsigned stored = 0;
        ASSERT_INT_EQ(sscanf(foot, "# crc32: %X", &stored), 1);
        ASSERT_INT_EQ(stored, crc32_of(buf, (size_t)(foot - buf)));
        free(buf);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, 1);
        lr_file *f = state_find_file(&s, "/foo.mkv");
        ASSERT(f != NULL);
        ASSERT_INT_EQ(f->drive_idx,        0);
        ASSERT_INT_EQ(f->size,             65536);
        ASSERT_INT_EQ(f->parity_pos_start, 0);
        ASSERT_INT_EQ(f->block_count,      1);
        ASSERT_INT_EQ(f->mtime_sec,        1234567890);
        ASSERT_INT_EQ(f->mtime_nsec,       123456789);
        ASSERT_INT_EQ(f->mode,             (int)(S_IFREG | 0644));
        ASSERT_INT_EQ(f->uid,              1001);
        ASSERT_INT_EQ(f->gid,              1002);
        state_done(&s);
    }
    cleanup();
}

/* Save a dir and reload it; verify all dir fields survive. */
static void test_roundtrip_dir(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        lr_dir *d = lr_dir_new("/movies");
        d->mode       = S_IFDIR | 0755;
        d->uid        = 500;
        d->gid        = 501;
        d->mtime_sec  = 9999999;
        d->mtime_nsec = 42;
        state_insert_dir(&s, d);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        lr_dir *d = state_find_dir(&s, "/movies");
        ASSERT(d != NULL);
        ASSERT_INT_EQ(d->mode,       (int)(S_IFDIR | 0755));
        ASSERT_INT_EQ(d->uid,        500);
        ASSERT_INT_EQ(d->gid,        501);
        ASSERT_INT_EQ(d->mtime_sec,  9999999);
        ASSERT_INT_EQ(d->mtime_nsec, 42);
        state_done(&s);
    }
    cleanup();
}

/* A file record missing any of its 11 fields is skipped, not half-loaded. */
static void test_short_record_skipped(void)
{
    write_content(CONTENT_PATH,
                  "file|d0|/short.txt|4096|0|1|1000000|500000000\n"
                  "file|d0|/nogid.txt|4096|2|1|1000000|500000000|100600|7\n"
                  "file|d0|/full.txt|4096|1|1|1000000|500000000|100600|7|8\n");

    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);

    ASSERT_INT_EQ(s.file_list.count, 1);
    ASSERT(state_find_file(&s, "/short.txt") == NULL);
    ASSERT(state_find_file(&s, "/nogid.txt") == NULL);    /* 10 fields */
    lr_file *f = state_find_file(&s, "/full.txt");
    ASSERT(f != NULL);
    if (f) {
        ASSERT_INT_EQ(f->mode, (int)(S_IFREG | 0600));
        ASSERT_INT_EQ(f->uid,  7);
        ASSERT_INT_EQ(f->gid,  8);
    }

    state_done(&s);
    cleanup();
}

/* The free positions are worked out from the records at load: whatever no
 * file holds below the high-water mark, however the allocator stood when
 * saved.  A gap that reaches the mark lowers it, as deleting the last file
 * does. */
static void test_allocator_persisted(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        alloc_positions(&s.drives[0].pos_alloc, 12);  /* next_free = 12 */
        state_insert_file(&s, mkfile("/a", 0, 2));     /* [0,2) */
        state_insert_file(&s, mkfile("/b", 4, 4));     /* [4,8) */
        /* [8,12) is never given back to the allocator: a leak the load
         * does not keep. */
        free_positions(&s.drives[0].pos_alloc, 2, 2);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        lr_pos_allocator *pa = &s.drives[0].pos_alloc;
        ASSERT_INT_EQ(pa->next_free, 8);
        uint32_t p1 = alloc_positions(pa, 2);
        uint32_t p2 = alloc_positions(pa, 4);
        ASSERT_INT_EQ(p1, 2);
        ASSERT_INT_EQ(p2, 8);
        state_done(&s);
    }
    cleanup();
}

/* Save a symlink and reload it; verify all 6 fields survive. */
static void test_roundtrip_symlink(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        lr_symlink *sl = lr_symlink_new("/link.txt", "/real.txt");
        sl->mtime_sec  = 1700000000;
        sl->mtime_nsec = 999999999;
        sl->uid        = 42;
        sl->gid        = 43;
        state_insert_symlink(&s, sl);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.symlink_list.count, 1);
        lr_symlink *sl = state_find_symlink(&s, "/link.txt");
        ASSERT(sl != NULL);
        ASSERT(strcmp(sl->target, "/real.txt") == 0);
        ASSERT_INT_EQ(sl->mtime_sec,  1700000000);
        ASSERT_INT_EQ(sl->mtime_nsec, 999999999);
        ASSERT_INT_EQ(sl->uid, 42);
        ASSERT_INT_EQ(sl->gid, 43);
        state_done(&s);
    }
    cleanup();
}

/* Names containing the record delimiters ('|', newline) or the escape
 * character survive a save/load round-trip, and the saved file keeps one
 * record per line. */
/* Random records, any byte a name may hold (pipes, backslashes, newlines,
 * high bytes), saved and loaded back, a few times over with fixed seeds:
 * every record comes back with every field. */
static uint64_t g_rng;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

/* A name component of 1..max bytes, never "." or "..", no '/' or NUL. */
static void rnd_name(char *out, unsigned max)
{
    static const char special[] = "|\\\n\r\t p.";
    unsigned n = 1 + rnd() % max;
    for (unsigned i = 0; i < n; i++) {
        unsigned r = rnd() % 4;
        char c = r == 0 ? special[rnd() % (sizeof(special) - 1)]
               : r == 1 ? (char)(0x80 + rnd() % 0x80)
               : (char)('a' + rnd() % 26);
        out[i] = c;
    }
    out[n] = '\0';
    if (strcmp(out, ".") == 0 || strcmp(out, "..") == 0)
        out[0] = 'x';
}

static void test_roundtrip_random(void)
{
    enum { NDIR = 12, NFILE = 150, NLINK = 40 };
    for (uint64_t seed = 1; seed <= 4; seed++) {
        unlink(CONTENT_PATH);
        lr_config cfg; make_config(&cfg);
        static char dirs[NDIR][200], files[NFILE][300], links[NLINK][300];
        static char targets[NLINK][300];
        static lr_file  fsave[NFILE];
        static lr_dir   dsave[NDIR];
        static lr_symlink lsave[NLINK];

        g_rng = seed * 0x9E3779B97F4A7C15ull;
        lr_state s; state_init(&s, &cfg);
        /* Directories: each below the root or an earlier one. */
        for (int i = 0; i < NDIR; i++) {
            char nm[64];
            rnd_name(nm, 20);
            const char *parent = i == 0 || rnd() % 3 == 0 ? "" : dirs[rnd() % i];
            snprintf(dirs[i], sizeof(dirs[i]), "%s/D%d%s", parent, i, nm);
            lr_dir *d = lr_dir_new(dirs[i]);
            d->mode       = S_IFDIR | (rnd() % 010000);
            d->uid        = rnd() % 0x7fffffff;
            d->gid        = rnd() % 0x7fffffff;
            d->mtime_sec  = (time_t)(rnd() % 4000000000u);
            d->mtime_nsec = (long)(rnd() % 1000000000u);
            dsave[i] = *d;
            state_insert_dir(&s, d);
        }
        /* Files in those directories (or the root), unique by an index in
         * the name, on positions that do not overlap, gaps between them. */
        for (int i = 0; i < NFILE; i++) {
            char nm[128];
            rnd_name(nm, 100);
            const char *parent = rnd() % 4 == 0 ? "" : dirs[rnd() % NDIR];
            snprintf(files[i], sizeof(files[i]), "%s/F%d%s", parent, i, nm);
            lr_file *f = lr_file_new(&s, 0, files[i]);
            uint32_t bc = rnd() % 5 == 0 ? 0 : 1 + rnd() % 40;
            if (rnd() % 3 == 0)
                alloc_positions(&s.drives[0].pos_alloc, 1 + rnd() % 7);   /* a gap */
            f->block_count      = bc;
            f->parity_pos_start = bc ? alloc_positions(&s.drives[0].pos_alloc, bc) : 0;
            f->size             = bc ? (int64_t)(bc - 1) * 65536 + 1 + rnd() % 65536 : 0;
            f->mode             = S_IFREG | (rnd() % 010000);
            f->uid              = rnd() % 0x7fffffff;
            f->gid              = rnd() % 0x7fffffff;
            f->mtime_sec        = (time_t)(rnd() % 4000000000u);
            f->mtime_nsec       = (long)(rnd() % 1000000000u);
            fsave[i] = *f;
            state_insert_file(&s, f);
        }
        /* Symlinks, any target (slashes and all). */
        for (int i = 0; i < NLINK; i++) {
            char nm[128];
            rnd_name(nm, 100);
            const char *parent = rnd() % 2 ? "" : dirs[rnd() % NDIR];
            snprintf(links[i], sizeof(links[i]), "%s/L%d%s", parent, i, nm);
            char a[128], b[128];
            rnd_name(a, 100);
            rnd_name(b, 100);
            snprintf(targets[i], sizeof(targets[i]), "%s%s/%s",
                     rnd() % 2 ? "/" : "../", a, b);
            lr_symlink *sl = lr_symlink_new(links[i], targets[i]);
            sl->uid        = rnd() % 0x7fffffff;
            sl->gid        = rnd() % 0x7fffffff;
            sl->mtime_sec  = (time_t)(rnd() % 4000000000u);
            sl->mtime_nsec = (long)(rnd() % 1000000000u);
            lsave[i] = *sl;
            state_insert_symlink(&s, sl);
        }
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);

        lr_state t; state_init(&t, &cfg);
        ASSERT_INT_EQ(metadata_load(&t), 0);
        ASSERT_INT_EQ(t.file_list.count, NFILE);
        ASSERT_INT_EQ(t.dir_list.count, NDIR);
        ASSERT_INT_EQ(t.symlink_list.count, NLINK);
        int bad = 0;
        for (int i = 0; i < NFILE; i++) {
            lr_file *f = state_find_file(&t, files[i]);
            const lr_file *w = &fsave[i];
            if (!f || f->drive_idx != 0 || f->size != w->size ||
                f->block_count != w->block_count ||
                (w->block_count && f->parity_pos_start != w->parity_pos_start) ||
                f->mode != w->mode || f->uid != w->uid || f->gid != w->gid ||
                f->mtime_sec != w->mtime_sec || f->mtime_nsec != w->mtime_nsec) {
                if (bad++ < 3)
                    printf("    seed %llu: file %d differs\n",
                           (unsigned long long)seed, i);
            }
        }
        for (int i = 0; i < NDIR; i++) {
            lr_dir *d = state_find_dir(&t, dirs[i]);
            const lr_dir *w = &dsave[i];
            if (!d || d->mode != w->mode || d->uid != w->uid || d->gid != w->gid ||
                d->mtime_sec != w->mtime_sec || d->mtime_nsec != w->mtime_nsec) {
                if (bad++ < 3)
                    printf("    seed %llu: dir %d differs\n",
                           (unsigned long long)seed, i);
            }
        }
        for (int i = 0; i < NLINK; i++) {
            lr_symlink *sl = state_find_symlink(&t, links[i]);
            const lr_symlink *w = &lsave[i];
            if (!sl || strcmp(sl->target, targets[i]) != 0 || sl->uid != w->uid ||
                sl->gid != w->gid || sl->mtime_sec != w->mtime_sec ||
                sl->mtime_nsec != w->mtime_nsec) {
                if (bad++ < 3)
                    printf("    seed %llu: symlink %d differs\n",
                           (unsigned long long)seed, i);
            }
        }
        ASSERT_INT_EQ(bad, 0);
        state_done(&t);
    }
    cleanup();
}

static void test_roundtrip_special_names(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    static const char *names[] = {
        "/a|b.txt", "/new\nline", "/back\\slash", "/lit\\n", "/lit\\p",
        "/trail\\", "/||\n\n\\\\",
    };
    const int n = (int)(sizeof(names) / sizeof(names[0]));

    /* --- save --- */
    {
        lr_state s; state_init(&s, &cfg);
        for (int i = 0; i < n; i++) {
            lr_file *f = calloc(1, sizeof(lr_file));
            char real[PATH_MAX + 8];
            snprintf(real, sizeof(real), "/tmp%s", names[i]);
            f->vpath     = strdup(names[i]);
            f->real_path = strdup(real);
            f->size             = 65536;
            f->parity_pos_start = (uint32_t)i;
            f->block_count      = 1;
            f->mode             = S_IFREG | 0600;
            state_insert_file(&s, f);
        }
        lr_dir *d = lr_dir_new("/dir|one\ntwo");
        d->mode = S_IFDIR | 0750;
        state_insert_dir(&s, d);

        lr_symlink *sl = lr_symlink_new("/l|nk", "tar|get\\x\ny");
        sl->uid = 7;
        state_insert_symlink(&s, sl);

        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* Every record is still exactly one line: header lines + n files +
     * 1 dir + 1 symlink + CRC footer. */
    {
        FILE *raw = fopen(CONTENT_PATH, "r");
        ASSERT(raw != NULL);
        int records = 0, c, at_line_start = 1;
        while ((c = fgetc(raw)) != EOF) {
            if (at_line_start && c != '#')
                records++;
            at_line_start = (c == '\n');
        }
        fclose(raw);
        ASSERT_INT_EQ(records, n + 2);
    }

    /* --- load --- */
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, n);
        for (int i = 0; i < n; i++) {
            lr_file *f = state_find_file(&s, names[i]);
            ASSERT(f != NULL);
            if (f) {
                ASSERT_INT_EQ(f->size,             65536);
                ASSERT_INT_EQ(f->parity_pos_start, i);
                ASSERT_INT_EQ(f->mode,             (int)(S_IFREG | 0600));
            }
        }
        ASSERT_INT_EQ(s.dir_list.count, 1);
        lr_dir *d = state_find_dir(&s, "/dir|one\ntwo");
        ASSERT(d != NULL);
        if (d)
            ASSERT_INT_EQ(d->mode, (int)(S_IFDIR | 0750));

        ASSERT_INT_EQ(s.symlink_list.count, 1);
        lr_symlink *sl = state_find_symlink(&s, "/l|nk");
        ASSERT(sl != NULL);
        if (sl) {
            ASSERT(strcmp(sl->target, "tar|get\\x\ny") == 0);
            ASSERT_INT_EQ(sl->uid, 7);
        }
        state_done(&s);
    }
    cleanup();
}

/* Records longer than PATH_MAX (long vpath + long symlink target) load intact. */
static void test_long_symlink_record(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);

    char vpath[PATH_MAX], target[PATH_MAX];
    memset(vpath, 'v', sizeof(vpath));   vpath[0] = '/';  vpath[PATH_MAX - 1] = '\0';
    memset(target, '|', sizeof(target)); target[PATH_MAX - 1] = '\0';

    {
        lr_state s; state_init(&s, &cfg);
        lr_symlink *sl = lr_symlink_new(vpath, target);
        sl->gid = 9;
        state_insert_symlink(&s, sl);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        lr_symlink *sl = state_find_symlink(&s, vpath);
        ASSERT(sl != NULL);
        if (sl) {
            ASSERT(strcmp(sl->target, target) == 0);
            ASSERT_INT_EQ(sl->gid, 9);
        }
        state_done(&s);
    }
    cleanup();
}

/* A content file that is cut short, or damaged, is refused: nothing of it
 * is loaded, and the caller must not go on to save over it. */
static void test_damaged_file_refused(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    {
        lr_state s; state_init(&s, &cfg);
        state_insert_file(&s, mkfile("/a", 0, 1));
        state_insert_file(&s, mkfile("/b", 1, 1));
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    size_t len;
    char *good = slurp(CONTENT_PATH, &len);
    ASSERT(good != NULL && len > 40);

    /* Cut short: the footer is gone. */
    spit(CONTENT_PATH, good, len - 20);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        ASSERT_INT_EQ(s.content_loaded, 0);
        state_done(&s);
    }

    /* One byte changed: the footer no longer matches. */
    char *bad = malloc(len);
    memcpy(bad, good, len);
    char *rec = strstr(bad, "file|d0|/a");
    ASSERT(rec != NULL);
    if (rec) rec[9] = 'z';
    spit(CONTENT_PATH, bad, len);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        state_done(&s);
    }

    /* Empty file (a save that died at the first byte). */
    spit(CONTENT_PATH, "", 0);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        state_done(&s);
    }

    /* The intact file still loads. */
    spit(CONTENT_PATH, good, len);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.content_loaded, 1);
        ASSERT_INT_EQ(s.file_list.count, 2);
        state_done(&s);
    }
    free(good); free(bad);
    cleanup();
}

/* With several content paths the newest intact copy is loaded, whichever
 * path it is on. */
static void test_newest_valid_copy_wins(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    snprintf(cfg.content_paths[1], PATH_MAX, "%s", CONTENT_PATH2);
    cfg.content_count = 2;

    size_t old_len, new_len;
    char *old_img, *new_img;
    {
        lr_state s; state_init(&s, &cfg);
        state_insert_file(&s, mkfile("/a", 0, 1));
        ASSERT_INT_EQ(metadata_save(&s), 0);
        old_img = slurp(CONTENT_PATH, &old_len);
        state_insert_file(&s, mkfile("/b", 1, 1));
        ASSERT_INT_EQ(metadata_save(&s), 0);
        new_img = slurp(CONTENT_PATH, &new_len);
        ASSERT(s.generation == 2);
        state_done(&s);
    }

    /* First path missed the last save. */
    spit(CONTENT_PATH, old_img, old_len);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, 2);
        ASSERT(s.generation == 2);
        state_done(&s);
    }

    /* First path damaged, second good. */
    spit(CONTENT_PATH, new_img, new_len / 2);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, 2);
        state_done(&s);
    }

    /* First path missing altogether, second good: not a new array. */
    unlink(CONTENT_PATH);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.content_loaded, 1);
        ASSERT_INT_EQ(s.file_list.count, 2);
        state_done(&s);
    }

    /* Newest copy damaged: the older intact one is better than nothing. */
    spit(CONTENT_PATH, old_img, old_len);
    spit(CONTENT_PATH2, new_img, new_len - 5);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.file_list.count, 1);
        ASSERT(s.generation == 1);
        state_done(&s);
    }

    /* A copy that exists but cannot be read (here: a directory) and no
     * other: refused, not taken for a new array. */
    unlink(CONTENT_PATH);
    unlink(CONTENT_PATH2);
    ASSERT_INT_EQ(mkdir(CONTENT_PATH2, 0755), 0);
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        state_done(&s);
    }
    rmdir(CONTENT_PATH2);

    free(old_img); free(new_img);
    cleanup();
}

/* A save that cannot reach a path says so, and leaves the file that was
 * there untouched. */
static void test_save_failure_reported(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    lr_state s; state_init(&s, &cfg);
    state_insert_file(&s, mkfile("/a", 0, 1));
    ASSERT_INT_EQ(metadata_save(&s), 0);

    size_t len;
    char *before = slurp(CONTENT_PATH, &len);

    /* Second path in a directory that does not exist. */
    snprintf(s.cfg.content_paths[1], PATH_MAX, "/tmp/lr_no_such_dir/content");
    s.cfg.content_count = 2;
    ASSERT_INT_EQ(metadata_save(&s), 1);                /* some, not all */

    /* Only the bad path. */
    snprintf(s.cfg.content_paths[0], PATH_MAX, "/tmp/lr_no_such_dir/content");
    s.cfg.content_count = 1;
    state_insert_file(&s, mkfile("/b", 1, 1));
    ASSERT_INT_EQ(metadata_save(&s), -1);

    /* The good path was rewritten by the partial save and not since. */
    size_t len2;
    char *after = slurp(CONTENT_PATH, &len2);
    ASSERT(after != NULL && strstr(after, "/a") != NULL &&
           strstr(after, "/b") == NULL);
    char tmp_name[600];
    snprintf(tmp_name, sizeof(tmp_name), "%s.tmp", CONTENT_PATH);
    ASSERT(access(tmp_name, F_OK) != 0);                /* no temp left */

    free(before); free(after);
    state_done(&s);
    cleanup();
}

/* The block size an array was created with cannot be changed. */
static void test_blocksize_mismatch_refused(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    {
        lr_state s; state_init(&s, &cfg);
        state_insert_file(&s, mkfile("/a", 0, 1));
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    cfg.block_size = 131072;
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), -1);
        state_done(&s);
    }
    cleanup();
}

/* Records for a drive the config no longer has are not dropped quietly. */
static void test_unknown_drive_refused(void)
{
    cleanup();
    write_content(CONTENT_PATH,
                  "# blocksize: 65536\n"
                  "file|d0|/here|65536|0|1|1|0|100644|0|0\n"
                  "file|gone|/lost|65536|0|1|1|0|100644|0|0\n");
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), -1);
    state_done(&s);

    /* A newer format than this build knows is refused too. */
    write_content(CONTENT_PATH, "# version: 99\n");
    state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), -1);
    state_done(&s);

    /* So is a file that does not start with the magic line, even with a
     * footer that matches. */
    write_raw_content(CONTENT_PATH, "# blocksize: 65536\n");
    state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), -1);
    state_done(&s);
    write_content(CONTENT_PATH, "# blocksize: 65536\n");
    state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    state_done(&s);
    cleanup();
}

/* A file whose path in its drive's directory would not fit in PATH_MAX
 * cannot be reached there (a cut-short path names another file): the mount
 * is refused.  One that just fits loads. */
static void test_unreachable_real_path_refused(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);           /* drive d0 at "/tmp/" */
    char *body = malloc(2 * PATH_MAX);
    for (int fits = 0; fits <= 1; fits++) {
        /* "/tmp/" + name: PATH_MAX bytes with its NUL, or one fewer */
        size_t name_len = PATH_MAX - 5 - (fits ? 1 : 0);
        char  *name = malloc(name_len + 1);
        memset(name, 'n', name_len);
        name[name_len] = '\0';
        snprintf(body, 2 * PATH_MAX,
                 "# blocksize: 65536\nfile|d0|/%s|65536|0|1|1|0|100644|0|0\n",
                 name);
        write_content(CONTENT_PATH, body);
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), fits ? 0 : -1);
        if (fits) {
            char *vpath = malloc(name_len + 2);
            vpath[0] = '/';
            memcpy(vpath + 1, name, name_len + 1);
            ASSERT(state_find_file(&s, vpath) != NULL);
            free(vpath);
        }
        state_done(&s);
        free(name);
    }
    free(body);
    cleanup();
}

/* A drive's place among the data lines fixes its weight in parity: the
 * loader notices when a drive that holds data has moved. */
static void test_drive_order_change_detected(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    snprintf(cfg.drives[1].name, 64, "d1");
    snprintf(cfg.drives[1].dir, PATH_MAX, "/tmp");
    snprintf(cfg.drives[2].name, 64, "d2");
    snprintf(cfg.drives[2].dir, PATH_MAX, "/tmp");
    cfg.drive_count = 3;
    {
        lr_state s; state_init(&s, &cfg);
        lr_file *f = mkfile("/a", 0, 2); f->drive_idx = 0;
        state_insert_file(&s, f);
        f = mkfile("/b", 0, 2); f->drive_idx = 1;
        state_insert_file(&s, f);
        s.drives[0].pos_alloc.next_free = 2;
        s.drives[1].pos_alloc.next_free = 2;   /* d2 holds nothing */
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }

    /* Same order, and a drive appended: fine. */
    lr_config c2 = cfg;
    snprintf(c2.drives[3].name, 64, "d3");
    snprintf(c2.drives[3].dir, PATH_MAX, "/tmp");
    c2.drive_count = 4;
    {
        lr_state s; state_init(&s, &c2);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.drive_order_changed, 0);
        state_done(&s);
    }

    /* The empty last drive removed: fine. */
    c2 = cfg;
    c2.drive_count = 2;
    {
        lr_state s; state_init(&s, &c2);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.drive_order_changed, 0);
        state_done(&s);
    }

    /* Two drives that hold data swapped: parity no longer matches. */
    c2 = cfg;
    snprintf(c2.drives[0].name, 64, "d1");
    snprintf(c2.drives[1].name, 64, "d0");
    {
        lr_state s; state_init(&s, &c2);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.drive_order_changed, 1);
        state_done(&s);
    }

    /* A drive inserted ahead of one that holds data: same. */
    c2 = cfg;
    snprintf(c2.drives[0].name, 64, "new");
    snprintf(c2.drives[1].name, 64, "d0");
    snprintf(c2.drives[2].name, 64, "d1");
    snprintf(c2.drives[3].name, 64, "d2");
    snprintf(c2.drives[3].dir, PATH_MAX, "/tmp");
    c2.drive_count = 4;
    {
        lr_state s; state_init(&s, &c2);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.drive_order_changed, 1);
        state_done(&s);
    }
    cleanup();
}

/* Which parity levels are in use survives a save and load. */
static void test_parity_levels_persisted(void)
{
    cleanup();
    lr_config cfg; make_config(&cfg);
    cfg.parity_levels = 3;
    {
        lr_state s; state_init(&s, &cfg);
        s.parity_valid = 0x5;
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ((int)s.parity_valid, 0x5);
        ASSERT_INT_EQ((int)s.parity_known, 3);
        state_done(&s);
    }
    /* A file that says nothing about parity: all configured levels. */
    write_content(CONTENT_PATH, "# blocksize: 65536\n");
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ((int)s.parity_valid, 0x7);
        ASSERT_INT_EQ((int)s.parity_known, 3);
        state_done(&s);
    }
    cleanup();
}

/* A file with no blocks holds no positions: its stale start does not move
 * the high-water mark (the positions below it would be lost), and is
 * cleared. */
static void test_empty_file_start_ignored(void)
{
    write_content(CONTENT_PATH,
                  "# drive_next_free: d0 4\n"
                  "file|d0|/a|262144|0|4|1000000|0|100644|0|0\n"
                  "file|d0|/empty|0|100|0|1000000|0|100644|0|0\n");
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    ASSERT_INT_EQ(s.drives[0].pos_alloc.next_free, 4);
    lr_file *e = state_find_file(&s, "/empty");
    ASSERT(e != NULL);
    if (e)
        ASSERT_INT_EQ(e->parity_pos_start, 0);
    ASSERT_INT_EQ(s.recover_dirty_count, 0);
    state_done(&s);
    cleanup();
}

/* A record whose block count does not match its size is not extended from
 * its stored start (that would take positions another file holds): it gets
 * a range of its own, and both ranges are recorded as suspect. */
/* Records whose path the mount could not have made (it would name
 * something outside the drive's directory) or that repeat a path already
 * loaded are skipped; a skipped file's positions are recomputed. */
static void test_bad_and_repeated_paths_skipped(void)
{
    ASSERT(metadata_vpath_ok("/a/b.txt", 0));
    ASSERT(metadata_vpath_ok("/.hidden/..x/x..", 0));
    ASSERT(metadata_vpath_ok("/", 1));
    ASSERT(!metadata_vpath_ok("/", 0));
    static const char *bad[] = { "", "a", "../x", "/..", "/../x", "/a/../../x",
                                 "/a/.", "/./a", "//a", "/a//b", "/a/" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        ASSERT(!metadata_vpath_ok(bad[i], 1));

    write_content(CONTENT_PATH,
                  "# drive_next_free: d0 8\n"
                  "file|d0|/../escape|65536|0|1|1000000|0|100644|0|0\n"
                  "file|d0|rel|65536|1|1|1000000|0|100644|0|0\n"
                  "file|d0|/ok|65536|2|1|1000000|0|100644|0|0\n"
                  "file|d0|/ok|65536|3|1|1000000|0|100644|0|0\n"
                  "dir|/ok|40755|0|0|0|0\n"
                  "dir|/d/../e|40755|0|0|0|0\n"
                  "dir|/|40700|0|0|0|0\n"
                  "symlink|/ok|t|0|0|0|0\n"
                  "symlink|/l/./x|t|0|0|0|0\n"
                  "symlink|/l|t|0|0|0|0\n");
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    ASSERT_INT_EQ(s.file_list.count, 1);
    lr_file *ok = state_find_file(&s, "/ok");
    ASSERT(ok != NULL && ok->parity_pos_start == 2);
    ASSERT_INT_EQ(s.dir_list.count, 1);             /* "/" only */
    ASSERT(state_find_dir(&s, "/") != NULL);
    ASSERT_INT_EQ(s.symlink_list.count, 1);         /* "/l" only */
    ASSERT(state_find_symlink(&s, "/l") != NULL);
    /* The positions of the three skipped files: 0, 1 and 3. */
    ASSERT_INT_EQ(s.recover_dirty_count, 3);
    ASSERT_INT_EQ(s.recover_dirty[0].start, 0);
    ASSERT_INT_EQ(s.recover_dirty[1].start, 1);
    ASSERT_INT_EQ(s.recover_dirty[2].start, 3);
    /* And they are free again. */
    ASSERT_INT_EQ(alloc_positions(&s.drives[0].pos_alloc, 2), 0);
    state_done(&s);
    cleanup();
}

/* Two files whose ranges overlap: the second (by position) gets a range of
 * its own, and both its old and new ranges are recomputed. */
static void test_overlapping_files_separated(void)
{
    write_content(CONTENT_PATH,
                  "# drive_next_free: d0 5\n"
                  "file|d0|/a|196608|0|3|1000000|0|100644|0|0\n"
                  "file|d0|/b|131072|2|2|1000000|0|100644|0|0\n"
                  "file|d0|/c|65536|4|1|1000000|0|100644|0|0\n");
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    lr_file *a = state_find_file(&s, "/a");
    lr_file *b = state_find_file(&s, "/b");
    ASSERT(a != NULL && b != NULL);
    if (a && b) {
        ASSERT_INT_EQ(a->parity_pos_start, 0);
        ASSERT_INT_EQ(a->block_count, 3);
        ASSERT_INT_EQ(b->block_count, 2);
        ASSERT_INT_EQ(b->parity_pos_start, 5);      /* [3,4) is too short */
        ASSERT(state_find_file_at_pos(&s, 0, 2) == a);
        ASSERT(state_find_file_at_pos(&s, 0, b->parity_pos_start + 1) == b);
        ASSERT_INT_EQ(s.recover_dirty_count, 2);
        ASSERT_INT_EQ(s.recover_dirty[0].start, 2);   /* old range */
        ASSERT_INT_EQ(s.recover_dirty[0].count, 2);
        ASSERT_INT_EQ(s.recover_dirty[1].start, b->parity_pos_start);
    }
    /* 3 is free: neither file holds it now. */
    ASSERT_INT_EQ(alloc_positions(&s.drives[0].pos_alloc, 1), 3);
    state_done(&s);
    cleanup();
}

/* A drive_next_free value that is not a plain number is skipped.  (What
 * the value says is whether the drive has held data, for the check that
 * the drive order has not changed: the allocator is recomputed from the
 * records.) */
static void test_bad_next_free_skipped(void)
{
    static const char *lines[] = { "-1", "12x", "99999999999", "4 5", "" };
    lr_config cfg; make_config(&cfg);
    snprintf(cfg.drives[1].name, 64, "d1");
    snprintf(cfg.drives[1].dir, PATH_MAX, "/tmp");
    cfg.drive_count = 2;
    for (size_t i = 0; i <= sizeof(lines) / sizeof(lines[0]); i++) {
        /* d1's line comes first: out of order, if it is taken. */
        char body[128];
        snprintf(body, sizeof(body), "# drive_next_free: d1 %s\n",
                 i < sizeof(lines) / sizeof(lines[0]) ? lines[i] : "4000000000");
        write_content(CONTENT_PATH, body);
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(s.drive_order_changed,
                      i == sizeof(lines) / sizeof(lines[0]));
        state_done(&s);
    }
    cleanup();
}

static void test_mismatched_record_replaced(void)
{
    write_content(CONTENT_PATH,
                  "# drive_next_free: d0 8\n"
                  "file|d0|/a|131072|0|2|1000000|0|100644|0|0\n"
                  "file|d0|/b|196608|2|1|1000000|0|100644|0|0\n"
                  "file|d0|/c|131072|3|2|1000000|0|100644|0|0\n");
    lr_config cfg; make_config(&cfg);
    lr_state  s;   state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    lr_file *b = state_find_file(&s, "/b");
    lr_file *c = state_find_file(&s, "/c");
    ASSERT(b != NULL && c != NULL);
    if (b && c) {
        ASSERT_INT_EQ(b->block_count, 3);
        ASSERT(b->parity_pos_start >= c->parity_pos_start + c->block_count ||
               b->parity_pos_start + b->block_count <= c->parity_pos_start);
        ASSERT(state_find_file_at_pos(&s, 0, b->parity_pos_start) == b);
        ASSERT(state_find_file_at_pos(&s, 0, 3) == c);
    }
    ASSERT_INT_EQ(s.recover_dirty_count, 2);
    ASSERT_INT_EQ(s.recover_dirty[0].start, 2);       /* the stored range */
    ASSERT_INT_EQ(s.recover_dirty[0].count, 1);
    if (b) {
        ASSERT_INT_EQ(s.recover_dirty[1].start, b->parity_pos_start);
        ASSERT_INT_EQ(s.recover_dirty[1].count, 3);
    }
    state_done(&s);
    cleanup();
}

/* Inode numbers: every kind of record keeps its own through a rename, a
 * save and a load; next_ino goes with them, so a number is not handed out
 * twice, even one whose record is gone.  Numbers that are missing, out of
 * range or held twice are given afresh. */
static void test_inode_numbers(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);
    uint64_t ia, id, il;
    {
        lr_state s; state_init(&s, &cfg);
        lr_file *a = mkfile("/a", 0, 1);
        state_insert_file(&s, a);
        lr_dir *d = lr_dir_new("/d");
        d->mode = S_IFDIR | 0755;
        state_insert_dir(&s, d);
        lr_symlink *l = lr_symlink_new("/d/l", "t");
        state_insert_symlink(&s, l);
        ASSERT(a->ino == LR_INO_ROOT + 1 && d->ino == a->ino + 1 &&
               l->ino == d->ino + 1);
        lr_file *b = mkfile("/b", 1, 1);
        state_insert_file(&s, b);
        ASSERT(b->ino == l->ino + 1);
        lr_file_free(state_remove_file(&s, "/b"));
        ia = a->ino; id = d->ino; il = l->ino;
        ASSERT_INT_EQ(state_rename_tree(&s, "/a", "/a2"), 0);
        ASSERT_INT_EQ(state_rename_tree(&s, "/d", "/e"), 0);
        ASSERT(a->ino == ia && d->ino == id && l->ino == il);
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
    }
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        lr_file *a = state_find_file(&s, "/a2");
        lr_dir *d = state_find_dir(&s, "/e");
        lr_symlink *l = state_find_symlink(&s, "/e/l");
        ASSERT(a && d && l);
        ASSERT(a->ino == ia && d->ino == id && l->ino == il);
        lr_file *c = mkfile("/c", 1, 1);
        state_insert_file(&s, c);
        ASSERT(c->ino == il + 2);          /* not /b's */
        state_done(&s);
    }

    write_content(CONTENT_PATH,
                  "# next_ino: 10\n"
                  "file|d0|/f1|0|0|0|1000000|0|100644|0|0|7\n"
                  "file|d0|/f2|0|0|0|1000000|0|100644|0|0|7\n"
                  "file|d0|/f3|0|0|0|1000000|0|100644|0|0\n"
                  "dir|/d1|40755|0|0|0|0|1\n"
                  "dir|/d2|40755|0|0|0|0|4611686018427387904\n"
                  "symlink|/s1|t|0|0|0|0|7x\n"
                  "symlink|/s2|t|0|0|0|0|25\n");
    {
        lr_state s; state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(state_find_file(&s, "/f1")->ino, 7);
        ASSERT_INT_EQ(state_find_file(&s, "/f3")->ino, 10);
        ASSERT_INT_EQ(state_find_dir(&s, "/d1")->ino, 11);
        ASSERT_INT_EQ(state_find_dir(&s, "/d2")->ino, 12);
        ASSERT_INT_EQ(state_find_symlink(&s, "/s1")->ino, 13);
        ASSERT_INT_EQ(state_find_symlink(&s, "/s2")->ino, 25);
        ASSERT_INT_EQ(state_find_file(&s, "/f2")->ino, 26);  /* past all */
        ASSERT_INT_EQ(s.next_ino, 27);
        /* Saved and loaded again: nothing moves. */
        ASSERT_INT_EQ(metadata_save(&s), 0);
        state_done(&s);
        state_init(&s, &cfg);
        ASSERT_INT_EQ(metadata_load(&s), 0);
        ASSERT_INT_EQ(state_find_file(&s, "/f2")->ino, 26);
        ASSERT_INT_EQ(state_find_dir(&s, "/d1")->ino, 11);
        ASSERT_INT_EQ(s.next_ino, 27);
        ASSERT_INT_EQ(state_check_inos(&s), 0);
        state_done(&s);
    }

    /* A directory without a record: a number from its path, the same each
     * time, in a range of its own. */
    uint64_t x = state_implicit_ino("/x/y");
    ASSERT(x == state_implicit_ino("/x/y"));
    ASSERT(x != state_implicit_ino("/x/z") && x != state_implicit_ino("/x"));
    ASSERT((x & LR_INO_IMPLICIT) && x < (LR_INO_IMPLICIT << 1));
    cleanup();
}

/* Directories to remove from drives that are back: no repeats, dropped
 * when the path is wanted again (a directory at or below it, a file or
 * symlink below it, a directory renamed there), kept through a save and a
 * load; a line naming an unknown drive or no valid path is skipped. */
static void test_gone_entries(void)
{
    unlink(CONTENT_PATH);
    lr_config cfg; make_config(&cfg);
    snprintf(cfg.drives[1].name, 64, "d1");
    snprintf(cfg.drives[1].dir, PATH_MAX, "/tmp");
    cfg.drive_count = 2;
    lr_state s; state_init(&s, &cfg);
    ASSERT_INT_EQ(state_add_gone(&s, "/a/b", 1), 0);
    ASSERT_INT_EQ(state_add_gone(&s, "/a/b", 1), 0);
    ASSERT_INT_EQ(state_add_gone(&s, "/a/b", 0), 0);
    ASSERT_INT_EQ(state_add_gone(&s, "/a/b|c\nd", 1), 0);
    ASSERT_INT_EQ(state_add_gone(&s, "/x", 0), 0);
    ASSERT_INT_EQ(state_add_gone(&s, "/y", 0), 0);
    ASSERT_INT_EQ(state_add_gone(&s, "/z", 1), 0);
    ASSERT_INT_EQ(s.gone_count, 6);

    /* A file at /a/b itself does not want the directory back; one below
     * /x does; so does a directory record at /y, and a tree renamed to
     * /z. */
    state_insert_file(&s, mkfile("/a/b", 0, 0));
    ASSERT_INT_EQ(s.gone_count, 6);
    lr_file_free(state_remove_file(&s, "/a/b"));
    state_insert_file(&s, mkfile("/x/f", 0, 0));
    ASSERT_INT_EQ(s.gone_count, 5);
    lr_dir *d = lr_dir_new("/y");
    d->mode = S_IFDIR | 0755;
    state_insert_dir(&s, d);
    ASSERT_INT_EQ(s.gone_count, 4);
    lr_dir *q = lr_dir_new("/q");
    q->mode = S_IFDIR | 0755;
    state_insert_dir(&s, q);
    ASSERT_INT_EQ(state_rename_tree(&s, "/q", "/z"), 0);
    ASSERT_INT_EQ(s.gone_count, 3);
    for (unsigned i = 0; i < s.gone_count; i++)
        ASSERT(strncmp(s.gone[i].vpath, "/a/b", 4) == 0);

    ASSERT_INT_EQ(metadata_save(&s), 0);
    state_done(&s);
    state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    ASSERT_INT_EQ(s.gone_count, 3);
    int seen = 0;
    for (unsigned i = 0; i < s.gone_count; i++) {
        if (!strcmp(s.gone[i].vpath, "/a/b") && s.gone[i].drive == 1) seen |= 1;
        if (!strcmp(s.gone[i].vpath, "/a/b") && s.gone[i].drive == 0) seen |= 2;
        if (!strcmp(s.gone[i].vpath, "/a/b|c\nd") && s.gone[i].drive == 1) seen |= 4;
    }
    ASSERT_INT_EQ(seen, 7);
    /* A directory record at /a wants /a/b?  No: only paths above a record
     * are wanted.  One at /a/b/c does. */
    lr_dir *a = lr_dir_new("/a");
    a->mode = S_IFDIR | 0755;
    state_insert_dir(&s, a);
    ASSERT_INT_EQ(s.gone_count, 3);
    lr_dir *c = lr_dir_new("/a/b/c");
    c->mode = S_IFDIR | 0755;
    state_insert_dir(&s, c);
    ASSERT_INT_EQ(s.gone_count, 1);
    state_done(&s);

    write_content(CONTENT_PATH,
                  "gone|d1|/ok\n"
                  "gone|nosuch|/unknown-drive\n"
                  "gone|d0|rel\n"
                  "gone|d0|/a/../b\n"
                  "gone|d0\n");
    state_init(&s, &cfg);
    ASSERT_INT_EQ(metadata_load(&s), 0);
    ASSERT_INT_EQ(s.gone_count, 1);
    ASSERT(strcmp(s.gone[0].vpath, "/ok") == 0 && s.gone[0].drive == 1);
    state_done(&s);
    cleanup();
}

int main(void)
{
    printf("test_metadata\n");
    test_path(CONTENT_PATH,  sizeof(CONTENT_PATH),  "meta.content");
    test_path(CONTENT_PATH2, sizeof(CONTENT_PATH2), "meta.content2");
    RUN(test_fresh_start_no_file);
    RUN(test_roundtrip_file);
    RUN(test_roundtrip_dir);
    RUN(test_roundtrip_symlink);
    RUN(test_short_record_skipped);
    RUN(test_roundtrip_special_names);
    RUN(test_roundtrip_random);
    RUN(test_long_symlink_record);
    RUN(test_allocator_persisted);
    RUN(test_damaged_file_refused);
    RUN(test_newest_valid_copy_wins);
    RUN(test_save_failure_reported);
    RUN(test_blocksize_mismatch_refused);
    RUN(test_unknown_drive_refused);
    RUN(test_unreachable_real_path_refused);
    RUN(test_drive_order_change_detected);
    RUN(test_parity_levels_persisted);
    RUN(test_empty_file_start_ignored);
    RUN(test_mismatched_record_replaced);
    RUN(test_bad_and_repeated_paths_skipped);
    RUN(test_overlapping_files_separated);
    RUN(test_bad_next_free_skipped);
    RUN(test_inode_numbers);
    RUN(test_gone_entries);
    REPORT();
}
