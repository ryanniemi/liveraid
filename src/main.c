#define FUSE_USE_VERSION 35
#include <fuse.h>
#include <fuse_lowlevel.h>

#include "sums.h"
#include "config.h"
#include "state.h"
#include "dcall.h"
#include "metadata.h"
#include "fuse_ops.h"
#include "parity.h"
#include "journal.h"
#include "rebuild.h"
#include "ctrl.h"
#include "lock.h"
#include "intent.h"
#include "drive.h"
#include "import.h"
#include "log.h"
#include "version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <libgen.h>
#include <limits.h>

/* SIGTERM, SIGINT, SIGHUP: leave the FUSE loop and shut down in order. */
static void term_handler(int sig)
{
    lr_request_exit(sig);
}

/* Is path a at or below path b?  Both absolute and resolved. */
static int path_under(const char *a, const char *b)
{
    size_t lb = strlen(b);
    if (lb == 1 && b[0] == '/')
        return 1;
    return strncmp(a, b, lb) == 0 && (a[lb] == '\0' || a[lb] == '/');
}

/* Resolve a path, or failing that its directory (a file that does not
 * exist yet).  Returns 0 or -1. */
static int resolve(const char *path, int want_dir, char *out)
{
    if (realpath(path, out))
        return 0;
    if (want_dir)
        return -1;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    return realpath(dirname(tmp), out) ? 0 : -1;
}

/*
 * The mountpoint must not be, contain, or lie inside anything liveraid
 * itself reads and writes: every access to a drive through such a path
 * would come back into the filesystem being served, and the workers end up
 * waiting on each other with no way out (not even SIGKILL).
 */
static int check_mountpoint(const lr_config *cfg, const char *mnt)
{
    char m[PATH_MAX], r[PATH_MAX];
    struct stat st;
    if (!realpath(mnt, m) || stat(m, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "liveraid: mountpoint '%s' is not a directory\n", mnt);
        return -1;
    }
    for (unsigned d = 0; d < cfg->drive_count; d++) {
        if (resolve(cfg->drives[d].dir, 1, r) != 0)
            continue;           /* missing: reported later */
        if (path_under(r, m) || path_under(m, r)) {
            fprintf(stderr, "liveraid: the mountpoint %s and data directory "
                            "%s (drive '%s') must not contain each other\n",
                    m, r, cfg->drives[d].name);
            return -1;
        }
    }
    for (unsigned i = 0; i < cfg->content_count; i++) {
        if (resolve(cfg->content_paths[i], 0, r) == 0 && path_under(r, m)) {
            fprintf(stderr, "liveraid: content file %s lies inside the "
                            "mountpoint %s\n", cfg->content_paths[i], m);
            return -1;
        }
    }
    for (unsigned i = 0; i < cfg->parity_levels; i++) {
        if (resolve(cfg->parity_path[i], 0, r) == 0 && path_under(r, m)) {
            fprintf(stderr, "liveraid: parity file %s lies inside the "
                            "mountpoint %s\n", cfg->parity_path[i], m);
            return -1;
        }
    }
    return 0;
}

/* One descriptor per open handle, plus one per drive for every parity
 * update: the usual soft limit of 1024 is soon reached. */
static void raise_fd_limit(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur == rl.rlim_max)
        return;
    rl.rlim_cur = rl.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
        fprintf(stderr, "liveraid: warning: cannot raise the open-file limit: "
                        "%s\n", strerror(errno));
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "liveraid %s\n"
        "\n"
        "Usage: %s -c CONFIG [FUSE_OPTIONS] [MOUNTPOINT]\n"
        "       %s CONFIG MOUNTPOINT [FUSE_OPTIONS]   (as mount.fuse3 runs it)\n"
        "       %s rebuild -c CONFIG -d DRIVE_NAME [-o] [-i]\n"
        "\n"
        "Options:\n"
        "  -c CONFIG    Path to liveraid.conf\n"
        "  -d           Enable FUSE debug output\n"
        "  -f           Run in foreground\n"
        "  -V           Print version and exit\n"
        "  MOUNTPOINT   Defaults to the config's `mountpoint`\n"
        "\n"
        "Signals (send to mounted process):\n"
        "  SIGUSR1      Verify parity — report mismatches, do not fix\n"
        "  SIGUSR2      Repair parity — rewrite any mismatched parity blocks\n"
        "\n"
        "Example:\n"
        "  %s -c /etc/liveraid.conf /mnt/array\n",
        lr_version, prog, prog, prog, prog);
}

int main(int argc, char *argv[])
{
    /* SIGUSR1/SIGUSR2 mean scrub and repair to a mounted array.  Their
     * default action ends the process: a signal sent by name (pkill,
     * killall) must not kill a rebuild, or a daemon still loading.  A
     * rebuild ignores them; a mount blocks them here, before any thread
     * exists, so that every thread inherits that, and the journal takes
     * them on a thread of its own once it runs (journal_serve_signals).
     * One sent meanwhile waits for it. */
    if (argc >= 2 && strcmp(argv[1], "rebuild") == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_IGN;
        sigaction(SIGUSR1, &sa, NULL);
        sigaction(SIGUSR2, &sa, NULL);
    } else {
        sigset_t usr;
        sigemptyset(&usr);
        sigaddset(&usr, SIGUSR1);
        sigaddset(&usr, SIGUSR2);
        pthread_sigmask(SIG_BLOCK, &usr, NULL);
    }

    /* Dispatch subcommands before FUSE argument processing */
    if (argc >= 2 && strcmp(argv[1], "rebuild") == 0)
        return cmd_rebuild(argc - 1, argv + 1);

    char *config_path = NULL;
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

    /* mount.fuse3 (an fstab line of type fuse.liveraid) runs
     * `liveraid SOURCE MOUNTPOINT -o OPTIONS`: with no -c, two arguments
     * that are not options are the config and the mountpoint. */
    if (!config_path) {
        int pos[3], npos = 0;
        for (int i = 1; i < fuse_argc && npos < 3; i++) {
            if (strcmp(fuse_argv[i], "-o") == 0) {
                i++;                    /* its value */
                continue;
            }
            if (fuse_argv[i][0] != '-')
                pos[npos++] = i;
        }
        if (npos == 2) {
            config_path = fuse_argv[pos[0]];
            memmove(&fuse_argv[pos[0]], &fuse_argv[pos[0] + 1],
                    (size_t)(fuse_argc - pos[0]) * sizeof(char *));
            fuse_argc--;
        }
    }

    /* Help is answered before anything is loaded or written. */
    if (show_help) {
        usage(argv[0]);
        int r = fuse_main(fuse_argc, fuse_argv, &lr_fuse_ops, NULL);
        free(fuse_argv);
        return r;
    }

    if (!config_path) {
        usage(argv[0]);
        free(fuse_argv);
        return 1;
    }

    /* Which mountpoint, and is a user-given max_threads there?  Parsed from
     * a copy: fuse_main parses the real arguments again. */
    char  cmdline_mnt[PATH_MAX] = "";
    int   have_max_threads = 0;
    {
        char **copy = malloc((size_t)(fuse_argc + 1) * sizeof(char *));
        if (!copy) {
            fprintf(stderr, "liveraid: out of memory\n");
            free(fuse_argv);
            return 1;
        }
        memcpy(copy, fuse_argv, (size_t)(fuse_argc + 1) * sizeof(char *));
        struct fuse_args a = FUSE_ARGS_INIT(fuse_argc, copy);
        struct fuse_cmdline_opts o;
        memset(&o, 0, sizeof(o));
        if (fuse_parse_cmdline(&a, &o) != 0) {
            fuse_opt_free_args(&a);
            free(copy);
            free(fuse_argv);
            return 1;
        }
        if (o.mountpoint)
            snprintf(cmdline_mnt, sizeof(cmdline_mnt), "%s", o.mountpoint);
        free(o.mountpoint);
        fuse_opt_free_args(&a);
        free(copy);
        for (int i = 1; i < fuse_argc; i++)
            if (strstr(fuse_argv[i], "max_threads"))
                have_max_threads = 1;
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

    /* ---- Mountpoint and FUSE options ----
     * The command line wins; otherwise the config's.  Kernel permission
     * checks are always on: liveraid does none of its own, and every
     * operation runs with the daemon's credentials.  libfuse's default of
     * 10 worker threads is soon used up by requests waiting on a slow
     * drive. */
    static char opt_mnt[PATH_MAX];
    if (!cmdline_mnt[0]) {
        if (!cfg->mountpoint[0]) {
            fprintf(stderr, "liveraid: no mountpoint: give one on the command "
                            "line or as `mountpoint` in the config\n");
            free(cfg);
            free(fuse_argv);
            return 1;
        }
        snprintf(opt_mnt, sizeof(opt_mnt), "%s", cfg->mountpoint);
        snprintf(cmdline_mnt, sizeof(cmdline_mnt), "%s", cfg->mountpoint);
    }
    if (check_mountpoint(cfg, cmdline_mnt) != 0) {
        free(cfg);
        free(fuse_argv);
        return 1;
    }
    {
        char **grown = realloc(fuse_argv, (size_t)(fuse_argc + 6) * sizeof(char *));
        if (!grown) {
            fprintf(stderr, "liveraid: out of memory\n");
            free(cfg);
            free(fuse_argv);
            return 1;
        }
        fuse_argv = grown;
        fuse_argv[fuse_argc++] = "-o";
        fuse_argv[fuse_argc++] = "default_permissions";
        if (!have_max_threads) {
            fuse_argv[fuse_argc++] = "-o";
            fuse_argv[fuse_argc++] = "max_threads=64";
        }
        if (opt_mnt[0])
            fuse_argv[fuse_argc++] = opt_mnt;
        fuse_argv[fuse_argc] = NULL;
    }

    /* Modes arrive from the kernel with the caller's umask already
     * applied; ours must not narrow them again.  Every file liveraid
     * creates for itself is given an explicit mode. */
    umask(0);
    raise_fd_limit();

    /* The working files (lock, intent log, bitmap, control socket) live
     * beside the first content file. */
    {
        char dir[PATH_MAX];
        struct stat st;
        snprintf(dir, sizeof(dir), "%s", cfg->content_paths[0]);
        if (stat(dirname(dir), &st) != 0 || !S_ISDIR(st.st_mode)) {
            fprintf(stderr,
                    "liveraid: the directory of the first content file (%s) "
                    "is not available.  It holds the array's lock, log and "
                    "bitmap.  If its disk is gone, put another `content` "
                    "line first.\n", cfg->content_paths[0]);
            free(cfg);
            free(fuse_argv);
            return 1;
        }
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
                    "change(s) %s; %u logged range(s) of positions being "
                    "written get their parity recomputed; %u file(s) had a "
                    "different size on disk than recorded and were "
                    "updated.\n",
                    rec.records,
                    rec.replayed ? "were replayed" : "were already saved",
                    rec.dirty, rec.resized);
            fprintf(stderr,
                    "liveraid: if the machine itself went down (power, "
                    "kernel), parity for blocks written in its last seconds "
                    "may still be out of date; run a repair (SIGUSR2, or "
                    "`scrub repair` on the control socket) to be sure.\n");
            /* A log on top of no content file: the array is not new. */
            if (rec.records > 0)
                state->content_loaded = 1;
            /* The machine went down, not just this process: the log may
             * have lost its last records, and with them the blocks they
             * said were written.  Such a block no longer matches its
             * checksum without being damaged. */
            if (rec.other_boot && !state->sums_suspect) {
                state->sums_suspect = 1;
                fprintf(stderr,
                        "liveraid: the intent log is from before the machine "
                        "restarted: until a repair has checked every "
                        "position, a block that does not match its checksum "
                        "is taken as written, not as damaged.\n");
            }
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
            if (stat(state->cfg.parity_path[p], &st) == 0 &&
                st.st_size > LR_PARITY_HDR) {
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

    /* ---- Array and drive identity ---- */
    if (!state->array_id[0]) {
        if (drive_new_array_id(state->array_id) != 0) {
            fprintf(stderr, "liveraid: cannot generate an array ID: %s\n",
                    strerror(errno));
            goto fail;
        }
    }
    uint64_t new_drives[4];
    if (drive_check_all(state, new_drives, 1) != 0)
        goto fail;
    if (drive_compute_reserved(state) != 0) {
        fprintf(stderr, "liveraid: out of memory\n");
        goto fail;
    }

    /* ---- Open parity files (if configured) ---- */
    uint32_t loaded_valid = state->parity_valid;
    if (state->cfg.parity_levels > 0) {
        unsigned known = state->parity_known < state->cfg.parity_levels
                             ? state->parity_known : state->cfg.parity_levels;
        lr_parity_handle *ph = calloc(1, sizeof(lr_parity_handle));
        int prc = ph ? parity_open(ph, &state->cfg, state->array_id,
                                   has_data ? known : 0) : -1;
        if (prc != 0) {
            if (prc == LR_PARITY_REFUSE)
                fprintf(stderr, "liveraid: not mounting\n");
            else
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
    int bitmap_rc = 0;
    {
        lr_journal *j = calloc(1, sizeof(lr_journal));
        if (!j || journal_init(j, state, 5000, state->cfg.parity_threads) != 0) {
            fprintf(stderr, "liveraid: journal_init failed\n");
            free(j);
            goto fail;
        }
        state->journal = j;

        /* A copy of the bitmap file beside every content file. */
        char        bm_paths[8][PATH_MAX + 8];
        const char *bm_ptrs[8];
        for (unsigned i = 0; i < state->cfg.content_count && i < 8; i++) {
            snprintf(bm_paths[i], sizeof(bm_paths[i]), "%s.bitmap",
                     state->cfg.content_paths[i]);
            bm_ptrs[i] = bm_paths[i];
        }
        bitmap_rc = journal_set_bitmap_paths(j, bm_ptrs, state->cfg.content_count);
        journal_clip(j, max_pos);
    }

    /* The bitmap file says where parity was left out of date.  If it cannot
     * be read, or there is none although the array has data (it is written
     * at every save), that could be anywhere. */
    int positions_unknown = 0;
    if ((bitmap_rc < 0 || (bitmap_rc > 0 && has_data)) &&
        state->cfg.parity_levels > 0 && has_data) {
        positions_unknown = 1;
        fprintf(stderr,
                "liveraid: WARNING: %s, so the positions with out-of-date "
                "parity are unknown and all parity will be recomputed.  "
                "Nothing can be recovered from parity until that is done.\n",
                bitmap_rc < 0 ? "the bitmap file cannot be used"
                              : "no bitmap file was found");
        state->parity_valid = 0;
    }

    /* Block checksums.  Where parity was left out of date is not known, so
     * neither is what the checksums describe: they start again (a new
     * array starts with none). */
    if (state->cfg.parity_levels > 0 &&
        sums_open(state, positions_unknown || !has_data ? LR_SUMS_RESET
                                                        : LR_SUMS_KEEP) != 0) {
        fprintf(stderr, "liveraid: out of memory\n");
        goto fail;
    }

    /* Positions the recovery above found suspect. */
    for (unsigned i = 0; i < state->recover_dirty_count; i++)
        journal_mark_dirty_range(state->journal,
                                 state->recover_dirty[i].drive,
                                 state->recover_dirty[i].start,
                                 state->recover_dirty[i].count);
    free(state->recover_dirty);
    state->recover_dirty       = NULL;
    state->recover_dirty_count = state->recover_dirty_cap = 0;

    /* ---- Adopt what the content file does not know ----
     * After an unclean shutdown, files made since the last save are on the
     * drives but not in the content file: look everywhere.  A drive that
     * joined just now may hold data from before: look there. */
    {
        uint64_t mask[4] = { 0 };
        int any = 0;
        for (unsigned d = 0; d < state->drive_count; d++)
            if (rec.found || (new_drives[d / 64] & (1ull << (d % 64)))) {
                mask[d / 64] |= 1ull << (d % 64);
                any = 1;
            }
        if (any) {
            lr_import_result ir;
            if (import_untracked(state, mask, "/", 0, &ir) != 0) {
                fprintf(stderr, "liveraid: out of memory adopting files\n");
                goto fail;
            }
            if (ir.files || ir.symlinks || ir.skipped || ir.temps_removed)
                fprintf(stderr, "liveraid: adopted %u file(s) and %u "
                                "symlink(s) found on the drives but not in the "
                                "content file (their parity is computed "
                                "shortly); %u left alone; %u interrupted "
                                "rebuild file(s) removed.\n",
                        ir.files, ir.symlinks, ir.skipped, ir.temps_removed);
        }
    }

    /* ---- Checkpoint before serving ----
     * Everything decided above goes to disk now: which parity levels can be
     * trusted (a level that is unavailable now and comes back at a later
     * mount must be known to have missed this session), the positions that
     * are dirty, the result of replaying the log, and for a new array its
     * first content file.  It also proves the content paths are writable
     * while there is still a terminal to say so on. */
    (void)loaded_valid;
    if (state->cfg.content_count > 0) {
        if (journal_checkpoint(state) < 0) {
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

        /* (SIGUSR1/SIGUSR2 have their handlers from the start of main.)
         * libfuse installs its own handlers for these only where it finds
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
    dcall_done(state);      /* after the journal worker, which uses it */
    if (state->parity) {
        parity_close(state->parity);
        free(state->parity);
        state->parity = NULL;
    }
    sums_close(state);
    lr_lock_release(state->lock_fd);
    g_state = NULL;
    state_done(state);
    free(state);
    free(fuse_argv);

    lr_log_finish();
    return lr_start_failed ? 1 : (ret == 0 ? lr_exit_status : ret);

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
    sums_close(state);
    lr_lock_release(state->lock_fd);
    g_state = NULL;
    state_done(state);
    free(state);
    free(fuse_argv);
    return 1;
}
