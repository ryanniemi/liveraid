#define FUSE_USE_VERSION 35
#include <fuse.h>

#include "config.h"
#include "state.h"
#include "metadata.h"
#include "fuse_ops.h"
#include "parity.h"
#include "journal.h"
#include "rebuild.h"
#include "ctrl.h"
#include "lock.h"
#include "intent.h"
#include "version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <signal.h>
#include <errno.h>
#include <sys/stat.h>

/* SIGUSR1 handler: request a scrub pass (verify parity, report mismatches) */
static void sigusr1_handler(int sig)
{
    (void)sig;
    if (g_state && g_state->journal)
        g_state->journal->scrub_pending = 1;
}

/* SIGUSR2 handler: request a repair pass (verify and fix mismatched parity) */
static void sigusr2_handler(int sig)
{
    (void)sig;
    if (g_state && g_state->journal)
        g_state->journal->repair_pending = 1;
}

/* SIGTERM, SIGINT, SIGHUP: leave the FUSE loop and shut down in order. */
static void term_handler(int sig)
{
    lr_request_exit(sig);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "liveraid %s\n"
        "\n"
        "Usage: %s -c CONFIG [FUSE_OPTIONS] MOUNTPOINT\n"
        "       %s rebuild -c CONFIG -d DRIVE_NAME [-o]\n"
        "\n"
        "Options:\n"
        "  -c CONFIG    Path to liveraid.conf\n"
        "  -d           Enable FUSE debug output\n"
        "  -f           Run in foreground\n"
        "  -V           Print version and exit\n"
        "\n"
        "Signals (send to mounted process):\n"
        "  SIGUSR1      Verify parity — report mismatches, do not fix\n"
        "  SIGUSR2      Repair parity — rewrite any mismatched parity blocks\n"
        "\n"
        "Example:\n"
        "  %s -c /etc/liveraid.conf /mnt/array\n",
        lr_version, prog, prog, prog);
}

int main(int argc, char *argv[])
{
    /* Dispatch subcommands before FUSE argument processing */
    if (argc >= 2 && strcmp(argv[1], "rebuild") == 0)
        return cmd_rebuild(argc - 1, argv + 1);

    char *config_path = NULL;
    int   opt;
    int   show_help = 0;

    /* Extract -c CONFIG before passing remaining args to fuse_main */
    /* We'll rebuild argv without -c CONFIG for fuse */
    char **fuse_argv = malloc((argc + 2) * sizeof(char *));
    if (!fuse_argv) {
        fprintf(stderr, "liveraid: out of memory\n");
        return 1;
    }
    int fuse_argc = 0;
    fuse_argv[fuse_argc++] = argv[0];

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        } else if (strncmp(argv[i], "-c", 2) == 0 && strlen(argv[i]) > 2) {
            config_path = argv[i] + 2;
        } else if (strcmp(argv[i], "-V") == 0 ||
                   strcmp(argv[i], "--version") == 0) {
            printf("liveraid %s\n", lr_version);
            free(fuse_argv);
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 ||
                   strcmp(argv[i], "-h") == 0) {
            show_help = 1;
            fuse_argv[fuse_argc++] = argv[i];
        } else {
            fuse_argv[fuse_argc++] = argv[i];
        }
    }
    fuse_argv[fuse_argc] = NULL;
    (void)opt; (void)show_help;

    if (!config_path) {
        usage(argv[0]);
        free(fuse_argv);
        return 1;
    }

    /* ---- Load config ---- */
    lr_config *cfg = calloc(1, sizeof(lr_config));
    if (!cfg) {
        fprintf(stderr, "liveraid: out of memory\n");
        free(fuse_argv);
        return 1;
    }

    if (config_load(config_path, cfg) != 0) {
        fprintf(stderr, "liveraid: failed to load config '%s'\n", config_path);
        free(cfg);
        free(fuse_argv);
        return 1;
    }

    /* ---- Initialize state ---- */
    lr_state *state = calloc(1, sizeof(lr_state));
    if (!state) {
        fprintf(stderr, "liveraid: out of memory\n");
        free(cfg);
        free(fuse_argv);
        return 1;
    }

    if (state_init(state, cfg) != 0) {
        fprintf(stderr, "liveraid: state_init failed\n");
        free(state);
        free(cfg);
        free(fuse_argv);
        return 1;
    }
    free(cfg); /* copied into state->cfg */

    /* A control-socket client that goes away must not kill the daemon.
     * Set before fuse_main, which then leaves the disposition alone. */
    signal(SIGPIPE, SIG_IGN);

    /* ---- One process per array ----
     * Held from here until exit.  Everything below reads state that a
     * running daemon is entitled to change, and writes state it would
     * overwrite. */
    if (state->cfg.content_count > 0) {
        long pid = 0;
        int  lfd = lr_lock_acquire(state->cfg.content_paths[0], &pid);
        if (lfd == LR_LOCK_BUSY) {
            if (pid > 0)
                fprintf(stderr, "liveraid: this array is already in use by "
                                "another liveraid process (pid %ld)\n", pid);
            else
                fprintf(stderr, "liveraid: this array is already in use by "
                                "another liveraid process\n");
        }
        if (lfd < 0) {
            state_done(state);
            free(state);
            free(fuse_argv);
            return 1;
        }
        state->lock_fd = lfd;
    }

    /* ---- Load metadata ----
     * Any failure is fatal: carrying on would serve, and at the first save
     * write back, a file table that is empty or half loaded. */
    if (metadata_load(state) != 0) {
        fprintf(stderr, "liveraid: cannot load the content file; not mounting\n");
        goto fail;
    }

    /* ---- Was the last shutdown clean? ----
     * A log left behind says it was not: apply it, and bring the file
     * records into line with what is on the drives. */
    char log_path[PATH_MAX + 8] = "";
    lr_intent_recovery rec = { 0 };
    if (state->cfg.content_count > 0) {
        snprintf(log_path, sizeof(log_path), "%s.log",
                 state->cfg.content_paths[0]);
        if (intent_recover(state, log_path, &rec) != 0) {
            fprintf(stderr, "liveraid: cannot recover from the intent log; "
                            "not mounting\n");
            goto fail;
        }
        if (rec.found) {
            fprintf(stderr,
                    "liveraid: the last shutdown was not clean.  %u logged "
                    "change(s) %s; %u file(s) had a different size on disk "
                    "than recorded and were updated.\n",
                    rec.records,
                    rec.replayed ? "were replayed" : "were already saved",
                    rec.resized);
            fprintf(stderr,
                    "liveraid: parity for blocks that were being written "
                    "when it stopped may be out of date; run a repair "
                    "(SIGUSR2, or `scrub repair` on the control socket) to "
                    "be sure.\n");
            /* A log on top of no content file: the array is not new. */
            if (rec.records > 0)
                state->content_loaded = 1;
        }
    }

    uint32_t max_pos = 0;
    for (unsigned d = 0; d < state->drive_count; d++)
        if (state->drives[d].pos_alloc.next_free > max_pos)
            max_pos = state->drives[d].pos_alloc.next_free;
    int has_data = state->content_loaded && max_pos > 0;

    /* No content file but parity that holds something: this is not a new
     * array, it is one whose content file has gone missing.  Starting empty
     * would hand out positions that parity already describes. */
    if (!state->content_loaded) {
        for (unsigned p = 0; p < state->cfg.parity_levels; p++) {
            struct stat st;
            if (stat(state->cfg.parity_path[p], &st) == 0 && st.st_size > 0) {
                fprintf(stderr,
                        "liveraid: no content file was found, but parity "
                        "file '%s' is not empty.  Is the disk holding the "
                        "content file mounted?  To start a new, empty array "
                        "remove the parity files first.\n",
                        state->cfg.parity_path[p]);
                goto fail;
            }
        }
    }

    /* ---- Open parity files (if configured) ---- */
    uint32_t loaded_valid = state->parity_valid;
    if (state->cfg.parity_levels > 0) {
        unsigned known = state->parity_known < state->cfg.parity_levels
                             ? state->parity_known : state->cfg.parity_levels;
        lr_parity_handle *ph = calloc(1, sizeof(lr_parity_handle));
        if (!ph || parity_open(ph, &state->cfg, has_data ? known : 0) != 0) {
            fprintf(stderr, "liveraid: out of memory opening parity\n");
            free(ph);
            goto fail;
        }
        state->parity = ph;
        state->parity_valid = parity_check_levels(state, 0);
    } else {
        state->parity_valid = 0;
    }

    /* ---- Set up journal ----
     * No threads yet: without -f, fuse_main forks into the background and
     * only the forking thread survives.  lr_init starts the journal worker
     * and the control thread once the serving process exists. */
    char bm_path[PATH_MAX + 8] = ""; /* +8 for ".bitmap\0" */
    int  bitmap_bad = 0;
    {
        lr_journal *j = calloc(1, sizeof(lr_journal));
        if (!j || journal_init(j, state, 5000, state->cfg.parity_threads) != 0) {
            fprintf(stderr, "liveraid: journal_init failed\n");
            free(j);
            goto fail;
        }
        state->journal = j;

        /* Set persistent bitmap path from first content path */
        if (state->cfg.content_count > 0) {
            snprintf(bm_path, sizeof(bm_path), "%s.bitmap",
                     state->cfg.content_paths[0]);
            if (journal_set_bitmap_path(j, bm_path) != 0)
                bitmap_bad = 1;
        }
    }

    /* The bitmap file says where parity was left out of date.  If it is
     * there but cannot be read, that could be anywhere. */
    if (bitmap_bad && has_data && state->cfg.parity_levels > 0) {
        fprintf(stderr,
                "liveraid: WARNING: the positions with out-of-date parity "
                "are unknown, so all parity will be recomputed.  Nothing can "
                "be recovered from parity until that is done.\n");
        state->parity_valid = 0;
    }

    /* Positions the recovery above found suspect. */
    for (unsigned i = 0; i < state->recover_dirty_count; i++)
        journal_mark_dirty_range(state->journal,
                                 state->recover_dirty[i].start,
                                 state->recover_dirty[i].count);
    free(state->recover_dirty);
    state->recover_dirty       = NULL;
    state->recover_dirty_count = state->recover_dirty_cap = 0;

    /* ---- Checkpoint before serving ----
     * Everything decided above goes to disk now: which parity levels can be
     * trusted (a level that is unavailable now and comes back at a later
     * mount must be known to have missed this session), the positions that
     * are dirty, the result of replaying the log, and for a new array its
     * first content file.  It also proves the content paths are writable
     * while there is still a terminal to say so on. */
    (void)loaded_valid;
    if (state->cfg.content_count > 0) {
        if (journal_checkpoint(state->journal) < 0) {
            fprintf(stderr, "liveraid: cannot save the content file; "
                            "not mounting\n");
            goto fail;
        }
        state->drive_order_changed = 0;
        if (intent_open(state, log_path) != 0) {
            fprintf(stderr, "liveraid: cannot start the intent log; "
                            "not mounting\n");
            goto fail;
        }
    }
    state->parity_known = state->cfg.parity_levels;

    /* ---- Open control socket (live rebuild, scrub) ---- */
    if (state->cfg.content_count > 0) {
        lr_ctrl *ctrl = calloc(1, sizeof(lr_ctrl));
        if (ctrl && ctrl_open(ctrl, state) == 0) {
            state->ctrl = ctrl;
        } else {
            fprintf(stderr, "liveraid: warning: could not open the control "
                            "socket, live rebuild unavailable\n");
            free(ctrl);
        }
    }

    fprintf(stderr, "liveraid %s starting\n", lr_version);

    /* ---- Set global state and install signal handlers ---- */
    g_state = state;

    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = sigusr1_handler;
        sigaction(SIGUSR1, &sa, NULL);
        sa.sa_handler = sigusr2_handler;
        sigaction(SIGUSR2, &sa, NULL);

        /* libfuse installs its own handlers for these only where it finds
         * the default, and puts the default back as soon as its loop ends,
         * which is before the destroy callback has saved anything.  Ours
         * stay for the life of the process. */
        sa.sa_handler = term_handler;
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT,  &sa, NULL);
        sigaction(SIGHUP,  &sa, NULL);
    }

    /* ---- Run FUSE ---- */
    int ret = fuse_main(fuse_argc, fuse_argv, &lr_fuse_ops, NULL);

    /* ---- Cleanup ----
     * The destroy callback has normally done all of this.  If the
     * filesystem never came up (lr_init did not run) there is nothing to
     * save: the state is what was loaded, and the journal was not started,
     * so the bitmap file is left as it was found. */
    if (state->mounted)
        lr_shutdown(state);
    /* Never mounted: nothing was logged, and the checkpoint above is on
     * disk.  That is a clean state. */
    intent_close(state, 1);
    if (state->ctrl) {
        ctrl_stop(state->ctrl);
        free(state->ctrl);
        state->ctrl = NULL;
    }
    if (state->journal) {
        journal_done(state->journal);
        free(state->journal);
        state->journal = NULL;
    }
    if (state->parity) {
        parity_close(state->parity);
        free(state->parity);
        state->parity = NULL;
    }
    lr_lock_release(state->lock_fd);
    state_done(state);
    free(state);
    free(fuse_argv);

    return ret;

fail:
    intent_close(state, 0);
    if (state->journal) {
        journal_done(state->journal);
        free(state->journal);
    }
    if (state->parity) {
        parity_close(state->parity);
        free(state->parity);
    }
    lr_lock_release(state->lock_fd);
    state_done(state);
    free(state);
    free(fuse_argv);
    return 1;
}
