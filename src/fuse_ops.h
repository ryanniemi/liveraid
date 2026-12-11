#ifndef LR_FUSE_OPS_H
#define LR_FUSE_OPS_H

#define FUSE_USE_VERSION 35
#include <fuse.h>

extern const struct fuse_operations lr_fuse_ops;

struct lr_state;

/* Ask the filesystem to stop serving and shut down.  Async-signal-safe;
 * meant for the SIGTERM/SIGINT/SIGHUP handler. */
void lr_request_exit(int sig);

/* Save everything and stop the background threads.  Runs from the destroy
 * callback; safe to call again afterwards. */
void lr_shutdown(struct lr_state *s);

#endif /* LR_FUSE_OPS_H */
