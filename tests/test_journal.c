#include "test_harness.h"
#include "journal.h"
#include "state.h"
#include "config.h"
#include "metadata.h"
#include "intent.h"
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdint.h>

/* Worker sleep interval used by these tests.  Long enough that a request the
 * worker fails to notice (and so sits out a full sleep) is unmistakable. */
#define INTERVAL_MS 2000
#define PROMPT_S    1.0

static lr_state g_test_state;   /* too large for the stack */

static void make_state(void)
{
    static lr_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.block_size       = 65536;
    cfg.placement_policy = LR_PLACE_ROUNDROBIN;
    cfg.parity_threads   = 1;
    snprintf(cfg.drives[0].name, 64,       "d0");
    snprintf(cfg.drives[0].dir,  PATH_MAX, "/tmp");
    cfg.drive_count = 1;
    state_init(&g_test_state, &cfg);   /* no parity: drains are no-ops */
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ */

/* Marked positions are gone after a flush, and a flush with nothing dirty
 * returns immediately. */
static void test_flush_drains(void)
{
    make_state();
    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_start(&j), 0);

    double t0 = now_s();
    journal_flush(&j);                       /* nothing dirty */
    ASSERT(now_s() - t0 < PROMPT_S);

    journal_mark_dirty_range(&j, LR_ALL_DRIVES, 0, 100);
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, 5000, 3);
    t0 = now_s();
    journal_flush(&j);
    ASSERT(now_s() - t0 < PROMPT_S);
    ASSERT(j.bitmap == NULL || j.bitmap_words == 0 || j.bitmap[0] == 0);
    ASSERT_INT_EQ(j.processing, 0);

    journal_done(&j);
    state_done(&g_test_state);
}

/* Back-to-back flushes: each request reaches the worker even when it arrives
 * while the worker is still finishing the previous cycle, instead of waiting
 * for the next sleep interval to expire. */
static void test_repeated_flush_is_prompt(void)
{
    make_state();
    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_start(&j), 0);

    double worst = 0;
    for (int i = 0; i < 2000 && worst < PROMPT_S; i++) {
        journal_mark_dirty_range(&j, LR_ALL_DRIVES, (uint32_t)i, 4);
        double t0 = now_s();
        journal_flush(&j);
        double t = now_s() - t0;
        if (t > worst) worst = t;
    }
    ASSERT(worst < PROMPT_S);

    journal_done(&j);
    state_done(&g_test_state);
}

/* Shutdown right after a flush: the stop request reaches the worker even if
 * it has not gone back to sleep yet. */
static void test_shutdown_is_prompt(void)
{
    make_state();

    double worst = 0;
    for (int i = 0; i < 500 && worst < PROMPT_S; i++) {
        lr_journal j;
        ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
        ASSERT_INT_EQ(journal_start(&j), 0);
        journal_mark_dirty_range(&j, LR_ALL_DRIVES, (uint32_t)i, 4);
        double t0 = now_s();
        journal_flush(&j);
        journal_done(&j);
        double t = now_s() - t0;
        if (t > worst) worst = t;
    }
    ASSERT(worst < PROMPT_S);

    state_done(&g_test_state);
}

/* A scrub request made while the worker is busy is picked up without waiting
 * for the sleep interval. */
static void test_scrub_request_is_prompt(void)
{
    make_state();
    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_start(&j), 0);

    double worst = 0;
    for (int i = 0; i < 20 && worst < PROMPT_S; i++) {
        journal_mark_dirty_range(&j, LR_ALL_DRIVES, (uint32_t)i, 4);
        journal_flush(&j);              /* leaves the worker finishing a cycle */
        double t0 = now_s();
        journal_scrub_request(&j);
        for (;;) {
            pthread_mutex_lock(&j.bitmap_lock);
            int pending = j.scrub_pending;
            pthread_mutex_unlock(&j.bitmap_lock);
            if (!pending || now_s() - t0 >= 2 * PROMPT_S)
                break;
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
        double t = now_s() - t0;
        if (t > worst) worst = t;
    }
    ASSERT(worst < PROMPT_S);

    journal_done(&j);
    state_done(&g_test_state);
}

/* SIGUSR2 and SIGUSR1, blocked as main blocks them, are taken by the
 * journal's signal thread: one sent before journal_start waits for it, one
 * sent after wakes the worker at once (no waiting for its interval), and
 * journal_done stops the thread without delay.  The scrub thread a request
 * starts is the sign it arrived (there is no parity: it ends at once). */
static int wait_scrub_thread(lr_journal *j, double limit)
{
    double t0 = now_s();
    while (!__atomic_load_n(&j->scrub_thread_started, __ATOMIC_ACQUIRE)) {
        if (now_s() - t0 >= limit)
            return 0;
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    return 1;
}

static void test_signals_served(void)
{
    sigset_t usr;
    sigemptyset(&usr);
    sigaddset(&usr, SIGUSR1);
    sigaddset(&usr, SIGUSR2);
    ASSERT_INT_EQ(pthread_sigmask(SIG_BLOCK, &usr, NULL), 0);

    make_state();
    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, 60 * 1000, 1), 0);
    journal_serve_signals(&j);
    kill(getpid(), SIGUSR2);                    /* before the thread runs */
    ASSERT_INT_EQ(journal_start(&j), 0);
    ASSERT(wait_scrub_thread(&j, PROMPT_S));
    ASSERT_INT_EQ(j.scrub_thread_repair, 1);

    /* The worker sleeps for a minute now: the signal must wake it. */
    struct timespec settle = { 0, 100 * 1000000 };
    nanosleep(&settle, NULL);
    pthread_join(j.scrub_thread, NULL);         /* reap it, as the worker would */
    __atomic_store_n(&j.scrub_thread_started, 0, __ATOMIC_RELEASE);
    kill(getpid(), SIGUSR1);
    ASSERT(wait_scrub_thread(&j, PROMPT_S));
    ASSERT_INT_EQ(j.scrub_thread_repair, 0);

    double t0 = now_s();
    journal_done(&j);
    ASSERT(now_s() - t0 < PROMPT_S);
    state_done(&g_test_state);
}

/* The drain hands each thread one chunk of the dirty positions: for every
 * count and thread count the chunks must tile [0, total) exactly, with no
 * chunk empty and none reaching past the end (5 positions on 4 threads used
 * to give the last thread a start beyond the array). */
static void test_chunks_tile_the_range(void)
{
    for (uint32_t total = 1; total <= 300; total++) {
        for (unsigned parts = 1; parts <= 64 && parts <= total; parts++) {
            uint32_t next = 0, lo = UINT32_MAX, hi = 0;
            for (unsigned t = 0; t < parts; t++) {
                uint32_t start, count;
                journal_chunk(total, parts, t, &start, &count);
                if (start != next || count == 0 || count > total - start) {
                    printf("    total=%u parts=%u t=%u: start=%u count=%u\n",
                           total, parts, t, start, count);
                    ASSERT(0);
                }
                next = start + count;
                if (count < lo) lo = count;
                if (count > hi) hi = count;
            }
            ASSERT_INT_EQ((int)next, (int)total);
            ASSERT(hi - lo <= 1);
        }
    }
}

/* A journal whose worker was never started (the mount did not come up):
 * flush returns instead of waiting for a drain that cannot happen, and
 * teardown leaves the crash bitmap on disk for the next mount. */
static void write_bitmap_file(const char *path, const char *magic,
                              uint32_t words_in_header, uint32_t words_written,
                              uint32_t set_word, uint64_t set_bits);

static void test_unstarted_journal(void)
{
    char path[] = "/tmp/lr_test_bitmap_XXXXXX";
    int fd = mkstemp(path);
    ASSERT(fd >= 0);
    close(fd);
    write_bitmap_file(path, "LRBM", 1, 1, 0, 8);       /* bit 3 set */

    make_state();
    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    journal_set_bitmap_path(&j, path);
    ASSERT(j.bitmap_words >= 1 && j.bitmap[0] == 8);   /* loaded */

    double t0 = now_s();
    journal_flush(&j);
    ASSERT(now_s() - t0 < PROMPT_S);
    ASSERT(j.bitmap[0] == 8);                          /* still dirty */

    journal_done(&j);
    ASSERT_INT_EQ(access(path, F_OK), 0);              /* kept */

    /* Started, flushed and shut down: the bitmap file says nothing is out
     * of date (it is kept, empty: header only). */
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    journal_set_bitmap_path(&j, path);
    ASSERT_INT_EQ(journal_start(&j), 0);
    journal_flush(&j);
    journal_done(&j);
    struct stat st;
    ASSERT_INT_EQ(stat(path, &st), 0);
    ASSERT_INT_EQ((int)st.st_size, 44);   /* header and checksum: empty */

    unlink(path);
    state_done(&g_test_state);
}


/* Every copy is written; the copies that exist are merged; one that cannot
 * be used makes the whole record unknown; none at all is reported as such. */
static void test_bitmap_copies(void)
{
    char pa[512], pb[512];
    test_path(pa, sizeof(pa), "bm_a");
    test_path(pb, sizeof(pb), "bm_b");
    const char *paths[2] = { pa, pb };
    unlink(paths[0]);
    unlink(paths[1]);
    make_state();
    lr_journal j;

    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_paths(&j, paths, 2), 1);     /* none */
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, 10, 1);
    ASSERT_INT_EQ(journal_save_bitmap(&j), 0);
    ASSERT_INT_EQ(access(paths[0], F_OK), 0);
    ASSERT_INT_EQ(access(paths[1], F_OK), 0);
    journal_done(&j);

    /* Copy b says 10, an older copy a says 20: both are dirty. */
    write_bitmap_file(paths[0], "LRBM", 1, 1, 0, 1ull << 20);
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_paths(&j, paths, 2), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 10), 1);
    ASSERT_INT_EQ(journal_position_stale(&j, 20), 1);
    journal_clip(&j, 15);
    ASSERT_INT_EQ(journal_position_stale(&j, 10), 1);
    ASSERT_INT_EQ(journal_position_stale(&j, 20), 0);
    journal_done(&j);

    /* One copy missing: the other is enough. */
    unlink(paths[0]);
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_paths(&j, paths, 2), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 10), 1);
    journal_done(&j);

    /* One copy damaged: unknown. */
    write_bitmap_file(paths[0], "XXXX", 1, 1, 0, 0);
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_paths(&j, paths, 2), -1);
    journal_done(&j);

    unlink(paths[0]);
    unlink(paths[1]);
    state_done(&g_test_state);
}

static void write_bitmap_file(const char *path, const char *magic,
                              uint32_t words_in_header, uint32_t words_written,
                              uint32_t set_word, uint64_t set_bits)
{
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    uint8_t hdr[40];                    /* magic, word count, array ID */
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, magic, 4);
    memcpy(hdr + 4, &words_in_header, 4);
    memcpy(hdr + 8, g_test_state.array_id, strnlen(g_test_state.array_id, 32));
    fwrite(hdr, 1, sizeof(hdr), f);
    uint64_t *bm = calloc(words_written ? words_written : 1, sizeof(uint64_t));
    if (set_word < words_written)
        bm[set_word] = set_bits;
    fwrite(bm, sizeof(uint64_t), words_written, f);
    uint32_t crc = metadata_crc32_update(0, hdr, sizeof(hdr));
    crc = metadata_crc32_update(crc, bm, (size_t)words_written * 8);
    fwrite(&crc, 4, 1, f);
    free(bm);
    fclose(f);
}

/* The bitmap file covers every position there can be, and one that cannot
 * be used is reported rather than taken for "nothing is stale". */
static void test_bitmap_load(void)
{
    char path[] = "/tmp/lr_test_bitmap_XXXXXX";
    int fd = mkstemp(path);
    ASSERT(fd >= 0);
    close(fd);
    make_state();
    lr_journal j;

    /* A position past 2^26 (word 2^20), which an earlier size cap refused. */
    uint32_t big_word = 1u << 20;
    write_bitmap_file(path, "LRBM", big_word + 1, big_word + 1, big_word, 1u << 5);
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, big_word * 64 + 5), 1);
    ASSERT_INT_EQ(journal_position_stale(&j, big_word * 64 + 6), 0);
    ASSERT(journal_stale_levels(&j, big_word * 64 + 5) == JOURNAL_ALL_LEVELS);
    journal_done(&j);

    /* No file: clean. */
    unlink(path);
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 3), 0);
    journal_done(&j);

    /* Wrong magic, a header that disagrees with the file size, a zero
     * count, a file cut short: all unusable. */
    struct { const char *magic; uint32_t hdr, written; } bad[] = {
        { "XXXX", 1, 1 },
        { "LRBM", 2, 1 },
        { "LRBM", 1, 3 },
        { "LRBM", 0, 1 },
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        write_bitmap_file(path, bad[i].magic, bad[i].hdr, bad[i].written, 0, 8);
        ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
        ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), -1);
        ASSERT_INT_EQ(journal_position_stale(&j, 3), 0);
        journal_done(&j);
    }
    /* One another array wrote (another ID in its header). */
    char saved_id[sizeof(g_test_state.array_id)];
    memcpy(saved_id, g_test_state.array_id, sizeof(saved_id));
    snprintf(g_test_state.array_id, sizeof(g_test_state.array_id),
             "%s", "0123456789abcdef0123456789abcdef");
    write_bitmap_file(path, "LRBM", 1, 1, 0, 8);
    memcpy(g_test_state.array_id, saved_id, sizeof(saved_id));
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), -1);
    ASSERT_INT_EQ(journal_position_stale(&j, 3), 0);
    journal_done(&j);

    FILE *f = fopen(path, "w");
    fputs("LRB", f);
    fclose(f);
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), -1);
    journal_done(&j);

    /* A flipped bit: the checksum no longer matches. */
    write_bitmap_file(path, "LRBM", 1, 1, 0, 8);
    {
        int bfd = open(path, O_RDWR);
        uint8_t b;
        ASSERT_INT_EQ((int)pread(bfd, &b, 1, 40), 1);   /* first data byte */
        b ^= 0x10;
        ASSERT_INT_EQ((int)pwrite(bfd, &b, 1, 40), 1);
        close(bfd);
    }
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), -1);
    journal_done(&j);

    /* An empty bitmap (header only) is "nothing out of date". */
    write_bitmap_file(path, "LRBM", 0, 0, 0, 0);
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 0), 0);
    journal_done(&j);

    unlink(path);
    state_done(&g_test_state);
}

/* An explicit save writes what is dirty, and removes the file when nothing
 * is. */
static void test_bitmap_save(void)
{
    char path[] = "/tmp/lr_test_bitmap_XXXXXX";
    int fd = mkstemp(path);
    ASSERT(fd >= 0);
    close(fd);
    unlink(path);

    make_state();
    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), 0);
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, 70, 3);
    /* And one far out (past 2^26, beyond an earlier loader limit). */
    const uint32_t far = 67108864u + 5;
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, far, 1);
    ASSERT_INT_EQ(journal_save_bitmap(&j), 0);
    ASSERT_INT_EQ(access(path, F_OK), 0);
    journal_done(&j);                                   /* never started: file kept */

    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 69), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 70), 1);
    ASSERT_INT_EQ(journal_position_stale(&j, 72), 1);
    ASSERT_INT_EQ(journal_position_stale(&j, 73), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, far), 1);
    ASSERT_INT_EQ(journal_position_stale(&j, far - 1), 0);

    /* Drained (no parity here, so the drain is a no-op): the save leaves an
     * empty file. */
    ASSERT_INT_EQ(journal_start(&j), 0);
    journal_flush(&j);
    ASSERT_INT_EQ(journal_save_bitmap(&j), 0);
    struct stat st;
    ASSERT_INT_EQ(stat(path, &st), 0);
    ASSERT_INT_EQ((int)st.st_size, 44);   /* header and checksum: empty */
    journal_done(&j);
    unlink(path);

    /* A path that cannot be written is an error, not silence. */
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, "/tmp/lr_no_such_dir/bitmap"), 0);
    journal_mark_dirty_range(&j, LR_ALL_DRIVES, 1, 1);
    ASSERT_INT_EQ(journal_save_bitmap(&j), -1);
    journal_done(&j);

    state_done(&g_test_state);
}

/* One scrub at a time. */
static void test_scrub_slot(void)
{
    make_state();
    lr_journal j;
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_scrub_begin(&j), 0);
    ASSERT_INT_EQ(journal_scrub_begin(&j), -1);
    journal_scrub_end(&j);
    ASSERT_INT_EQ(journal_scrub_begin(&j), 0);
    journal_scrub_end(&j);
    journal_done(&j);
    state_done(&g_test_state);
}

/* A checkpoint saves the dirty positions in the bitmap file and leaves in
 * the intent log only what was dirtied after it; a mount after a crash then
 * knows both. */
static void test_checkpoint_and_log(void)
{
    char dir[] = "/tmp/lr_test_ckpt_XXXXXX";
    ASSERT(mkdtemp(dir) != NULL);

    static lr_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.block_size       = 65536;
    cfg.placement_policy = LR_PLACE_ROUNDROBIN;
    cfg.parity_threads   = 1;
    snprintf(cfg.drives[0].name, 64, "d0");
    snprintf(cfg.drives[0].dir, PATH_MAX, "%s/", dir);
    cfg.drive_count = 1;
    snprintf(cfg.content_paths[0], PATH_MAX, "%s/content", dir);
    cfg.content_count = 1;
    char log[PATH_MAX + 16], bm[PATH_MAX + 16];
    snprintf(log, sizeof(log), "%s/content.log", dir);
    snprintf(bm, sizeof(bm), "%s/content.bitmap", dir);

    state_init(&g_test_state, &cfg);
    g_test_state.drives[0].pos_alloc.next_free = 100;
    lr_journal *j = calloc(1, sizeof(*j));
    ASSERT_INT_EQ(journal_init(j, &g_test_state, INTERVAL_MS, 1), 0);
    g_test_state.journal = j;
    ASSERT(journal_set_bitmap_path(j, bm) >= 0);
    ASSERT_INT_EQ(journal_checkpoint(&g_test_state), 0);
    ASSERT_INT_EQ(intent_open(&g_test_state, log), 0);

    journal_mark_dirty_range(j, LR_ALL_DRIVES, 10, 3);        /* logged, then saved */
    ASSERT_INT_EQ(journal_checkpoint(&g_test_state), 0);
    journal_mark_dirty_range(j, LR_ALL_DRIVES, 11, 1);        /* dirty already: not logged */
    journal_mark_dirty_range(j, LR_ALL_DRIVES, 50, 2);        /* logged after the checkpoint */
    ASSERT_INT_EQ(intent_sync(&g_test_state), 0);

    /* "Crash": nothing more is saved. */
    intent_close(&g_test_state, 0);
    g_test_state.journal = NULL;
    journal_done(j);                           /* never started: file kept */
    free(j);
    state_done(&g_test_state);

    state_init(&g_test_state, &cfg);
    ASSERT_INT_EQ(metadata_load(&g_test_state), 0);
    lr_intent_recovery r;
    ASSERT_INT_EQ(intent_recover(&g_test_state, log, &r), 0);
    ASSERT_INT_EQ(r.found, 1);
    ASSERT_INT_EQ(r.dirty, 1);
    ASSERT_INT_EQ(g_test_state.recover_dirty_count, 1);
    ASSERT_INT_EQ(g_test_state.recover_dirty[0].start, 50);
    ASSERT_INT_EQ(g_test_state.recover_dirty[0].count, 2);

    lr_journal j2;
    ASSERT_INT_EQ(journal_init(&j2, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j2, bm), 0);
    ASSERT_INT_EQ(journal_position_stale(&j2, 9), 0);
    ASSERT_INT_EQ(journal_position_stale(&j2, 10), 1);
    ASSERT_INT_EQ(journal_position_stale(&j2, 12), 1);
    ASSERT_INT_EQ(journal_position_stale(&j2, 50), 0);  /* the log's, not the file's */
    journal_done(&j2);
    state_done(&g_test_state);

    char cmd[PATH_MAX + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    ASSERT_INT_EQ(system(cmd), 0);
}

int main(void)
{
    printf("test_journal\n");
    RUN(test_flush_drains);
    RUN(test_repeated_flush_is_prompt);
    RUN(test_shutdown_is_prompt);
    RUN(test_scrub_request_is_prompt);
    RUN(test_signals_served);
    RUN(test_chunks_tile_the_range);
    RUN(test_unstarted_journal);
    RUN(test_bitmap_load);
    RUN(test_bitmap_save);
    RUN(test_bitmap_copies);
    RUN(test_scrub_slot);
    RUN(test_checkpoint_and_log);
    REPORT();
}
