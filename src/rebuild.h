#ifndef LR_REBUILD_H
#define LR_REBUILD_H

/*
 * Entry point for the "liveraid rebuild -c CONFIG -d DRIVE_NAME [-o] [-i]"
 * subcommand.  Reconstructs the files assigned to the named drive from
 * parity, into the drive's directory.  When the array is mounted, the
 * running process does it (through the control socket) and this relays its
 * progress; otherwise it runs offline, without FUSE.
 * Returns 0 if no file failed (files skipped as present or busy count as
 * done: they are reported), 1 if a file failed or the rebuild could not run.
 */
int cmd_rebuild(int argc, char *argv[]);

#endif /* LR_REBUILD_H */
