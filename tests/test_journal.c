#include "test_harness.h"
#include "journal.h"
#include "state.h"
#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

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

int main(void)
{
    printf("test_journal\n");
    RUN(test_flush_drains);
    RUN(test_repeated_flush_is_prompt);
    RUN(test_shutdown_is_prompt);
    RUN(test_scrub_request_is_prompt);
    REPORT();
}
