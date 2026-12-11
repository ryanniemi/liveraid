#ifndef LR_LOG_H
#define LR_LOG_H

/*
 * Messages go to stderr.  A mount without -f runs in the background, where
 * libfuse points stderr at /dev/null and every warning would be lost.
 * lr_log_to_syslog, called once the process serves the filesystem, checks
 * for that and then sends stderr to syslog (facility daemon, ident
 * "liveraid") through a pipe and a thread that reads it: every message is
 * kept without each call site knowing.  A line with "ERROR" in it is logged
 * at LOG_ERR, one with "WARNING" or "warning" at LOG_WARNING, the rest at
 * LOG_NOTICE.  A message that would block (syslog not keeping up) is
 * dropped rather than holding up the filesystem.
 *
 * Returns 1 if stderr now goes to syslog, 0 if it was left alone (it goes
 * somewhere already), -1 on failure (left alone).
 */
int  lr_log_to_syslog(void);

/* Pass on what is still in the pipe and stop the thread.  Call before the
 * process exits; a no-op if lr_log_to_syslog did nothing. */
void lr_log_finish(void);

#endif /* LR_LOG_H */
