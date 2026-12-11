#ifndef LR_LOCK_H
#define LR_LOCK_H

/*
 * Instance lock: one process at a time may own an array.
 *
 * The lock is an exclusive flock on `<first_content_path>.lock`, held by the
 * mounted daemon from before it loads the content file until it exits, and by
 * an offline rebuild for as long as it runs.  The kernel drops it when the
 * holder dies, so a crash leaves nothing to clean up.
 *
 * The file holds one line, "running PID" or "stopping PID".  A daemon marks
 * itself stopping when the filesystem has been unmounted and it is draining
 * parity and saving the content file: `fusermount3 -u` returns before that
 * work is done, so whoever comes next has to wait for it rather than start
 * from the content file the old daemon is about to replace.
 */

#define LR_LOCK_BUSY (-2)

/*
 * Take the lock for the array whose first content path is given.
 *
 * Returns the lock's file descriptor (keep it open for as long as the lock
 * is needed), LR_LOCK_BUSY if another process holds it, or -1 on error
 * (message on stderr).  If the holder is stopping, waits for it to exit.
 * When LR_LOCK_BUSY is returned and holder_pid is not NULL, *holder_pid is
 * the pid recorded in the file (0 if unknown).
 */
int  lr_lock_acquire(const char *content_path, long *holder_pid);

/* Record this process as "running" (call again after daemonizing: the pid
 * changes) or as "stopping".  fd < 0 is ignored. */
void lr_lock_set_running(int fd);
void lr_lock_set_stopping(int fd);

/* Release the lock.  fd < 0 is ignored. */
void lr_lock_release(int fd);

#endif /* LR_LOCK_H */
