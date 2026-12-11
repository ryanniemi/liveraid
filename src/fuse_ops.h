#ifndef LR_FUSE_OPS_H
#define LR_FUSE_OPS_H

#define FUSE_USE_VERSION 35
#include <fuse.h>
#include <signal.h>

extern const struct fuse_operations lr_fuse_ops;

struct lr_state;

/* Ask the filesystem to stop serving and shut down.  Async-signal-safe;
 * meant for the SIGTERM/SIGINT/SIGHUP handler. */
void lr_request_exit(int sig);

/* Set by the init callback when the mount could not be brought up fully
 * (the journal worker did not start); the filesystem then exits at once. */
extern volatile sig_atomic_t lr_start_failed;

/* Set at unmount when the array is left without current parity somewhere
 * (positions stale, a level taken out of use) or without a saved content
 * file: the process then exits with LR_EXIT_DEGRADED instead of 0. */
#define LR_EXIT_DEGRADED 2
extern int lr_exit_status;

/* Save everything and stop the background threads.  Runs from the destroy
 * callback; safe to call again afterwards. */
void lr_shutdown(struct lr_state *s);

#endif /* LR_FUSE_OPS_H */
