#ifndef LR_CTRL_H
#define LR_CTRL_H

#include <pthread.h>
#include <limits.h>

/* Forward declaration; state.h is included by ctrl.c which needs full type */
struct lr_state;

/*--------------------------------------------------------------------
 * Control server: Unix domain socket listener for live rebuild.
 * The running liveraid process creates this socket so that
 * `liveraid rebuild` can rebuild a failed drive without unmounting.
 *------------------------------------------------------------------*/
/* Connections served at once.  Only one of them runs a long command
 * (rebuild, scrub, import); the others get "error busy", or their status. */
#define LR_CTRL_CONNS 4

struct lr_ctrl;

/* One connection and the thread serving it. */
typedef struct lr_ctrl_conn {
    struct lr_ctrl  *ctrl;
    pthread_t        thread;
    int              fd;                    /* -1 once the thread is done with it */
    int              dead;                  /* its client has gone away */
    int              joinable;              /* thread created, not yet joined */
    int              finished;              /* thread has returned */
} lr_ctrl_conn;

typedef struct lr_ctrl {
    int              sock_fd;               /* listening fd; -1 when stopped */
    pthread_t        thread;
    int              started;               /* accept thread exists */
    int              running;
    volatile int     stop;                  /* set by ctrl_stop: commands give up */
    pthread_mutex_t  conn_lock;             /* guards conns[].fd, .joinable,
                                               .finished, and busy */
    lr_ctrl_conn     conns[LR_CTRL_CONNS];
    char             busy[96];              /* long command running, "" if none */
    char             busy_tag[80];          /* the same for status: rebuild:NAME,
                                               scrub, repair, import */
    struct lr_state *state;
    char             sock_path[PATH_MAX + 8];
} lr_ctrl;

/*
 * Bind and listen on a Unix domain socket at <content_paths[0]>.ctrl.
 * Creates no thread, so it can run before the process daemonizes and
 * report failure while stderr is still the terminal.
 * Returns 0 on success, -1 on failure.
 */
int  ctrl_open(lr_ctrl *c, struct lr_state *s);

/*
 * Spawn the accept thread on a socket opened by ctrl_open.  Call from the
 * process that serves the filesystem (the FUSE init callback): a thread
 * created before the fork into the background would not survive it.
 * Returns 0 on success, -1 on failure.
 */
int  ctrl_start(lr_ctrl *c);

/*
 * Stop the control server.  Shuts the socket down (unblocks accept), joins
 * the accept thread, stops reading from every connection being served and
 * tells its command to give up (a rebuild stops at the block it is on, a
 * scrub at the position it is on); the command's last reply still goes out.
 * A connection whose thread has not finished within 2 s is cut off.  Joins
 * the threads and unlinks the socket path.  Safe to call multiple times or
 * when open failed (sock_fd == -1).
 */
void ctrl_stop(lr_ctrl *c);

#endif /* LR_CTRL_H */
