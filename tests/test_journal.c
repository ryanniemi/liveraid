#include "test_harness.h"
#include "journal.h"
#include "state.h"
#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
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

    journal_mark_dirty_range(&j, 0, 100);
    journal_mark_dirty_range(&j, 5000, 3);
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
        journal_mark_dirty_range(&j, (uint32_t)i, 4);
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
        journal_mark_dirty_range(&j, (uint32_t)i, 4);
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
        journal_mark_dirty_range(&j, (uint32_t)i, 4);
        journal_flush(&j);              /* leaves the worker finishing a cycle */
        double t0 = now_s();
        journal_scrub_request(&j);
        while (j.scrub_pending && now_s() - t0 < 2 * PROMPT_S) {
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
static void test_unstarted_journal(void)
{
    char path[] = "/tmp/lr_test_bitmap_XXXXXX";
    int fd = mkstemp(path);
    ASSERT(fd >= 0);
    /* magic, 1 word, bit 3 set */
    unsigned char img[16] = { 'L','R','B','M', 1,0,0,0, 8,0,0,0,0,0,0,0 };
    ASSERT_INT_EQ((int)write(fd, img, sizeof(img)), (int)sizeof(img));
    close(fd);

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

    /* Started, flushed and shut down: the bitmap file is removed. */
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    journal_set_bitmap_path(&j, path);
    ASSERT_INT_EQ(journal_start(&j), 0);
    journal_flush(&j);
    journal_done(&j);
    ASSERT(access(path, F_OK) != 0);

    unlink(path);
    state_done(&g_test_state);
}

static void write_bitmap_file(const char *path, const char *magic,
                              uint32_t words_in_header, uint32_t words_written,
                              uint32_t set_word, uint64_t set_bits)
{
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fwrite(magic, 1, 4, f);
    fwrite(&words_in_header, sizeof(words_in_header), 1, f);
    uint64_t *bm = calloc(words_written ? words_written : 1, sizeof(uint64_t));
    if (set_word < words_written)
        bm[set_word] = set_bits;
    fwrite(bm, sizeof(uint64_t), words_written, f);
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
        { "LRBM", 0, 0 },
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        write_bitmap_file(path, bad[i].magic, bad[i].hdr, bad[i].written, 0, 8);
        ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
        ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), -1);
        ASSERT_INT_EQ(journal_position_stale(&j, 3), 0);
        journal_done(&j);
    }
    FILE *f = fopen(path, "w");
    fputs("LRB", f);
    fclose(f);
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), -1);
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
    journal_mark_dirty_range(&j, 70, 3);
    ASSERT_INT_EQ(journal_save_bitmap(&j), 0);
    ASSERT_INT_EQ(access(path, F_OK), 0);
    journal_done(&j);                                   /* never started: file kept */

    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, path), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 69), 0);
    ASSERT_INT_EQ(journal_position_stale(&j, 70), 1);
    ASSERT_INT_EQ(journal_position_stale(&j, 72), 1);
    ASSERT_INT_EQ(journal_position_stale(&j, 73), 0);

    /* Drained (no parity here, so the drain is a no-op): the save removes
     * the file. */
    ASSERT_INT_EQ(journal_start(&j), 0);
    journal_flush(&j);
    ASSERT_INT_EQ(journal_save_bitmap(&j), 0);
    ASSERT(access(path, F_OK) != 0);
    journal_done(&j);

    /* A path that cannot be written is an error, not silence. */
    ASSERT_INT_EQ(journal_init(&j, &g_test_state, INTERVAL_MS, 1), 0);
    ASSERT_INT_EQ(journal_set_bitmap_path(&j, "/tmp/lr_no_such_dir/bitmap"), 0);
    journal_mark_dirty_range(&j, 1, 1);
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

int main(void)
{
    printf("test_journal\n");
    RUN(test_flush_drains);
    RUN(test_repeated_flush_is_prompt);
    RUN(test_shutdown_is_prompt);
    RUN(test_scrub_request_is_prompt);
    RUN(test_chunks_tile_the_range);
    RUN(test_unstarted_journal);
    RUN(test_bitmap_load);
    RUN(test_bitmap_save);
    RUN(test_scrub_slot);
    REPORT();
}
