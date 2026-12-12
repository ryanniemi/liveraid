# AGENTS.md

This file provides guidance to AI coding agents working with this repository.
For user-facing documentation see [README.md](README.md); for implementation
details see [INTERNALS.md](INTERNALS.md). Open defects from the review of
2026-12-10 are indexed in [KNOWN_ISSUES.md](KNOWN_ISSUES.md), with the full
write-up of each in [REVIEW-2026-12-10.md](REVIEW-2026-12-10.md); check there
before working on a module, and move an entry to "Fixed" when you fix it.

## Project Overview

liveraid is a FUSE filesystem that merges multiple data drives into a single namespace with live erasure-coded parity. Files are stored whole on one drive (no striping). Parity is maintained via a write-back journal: writes go immediately to the data drive, and a background thread computes and writes parity asynchronously. Up to 6 parity levels using ISA-L Cauchy-matrix GF(2⁸) erasure coding with AVX2 acceleration.

## Build Commands

```bash
make          # Compile binary → ./liveraid
make test     # Build and run all unit tests (no extra dependencies)
make clean    # Remove objects, binary, and test binaries
make install  # PREFIX (/usr/local) and DESTDIR honoured; make uninstall
make tsan     # ./liveraid-tsan, a ThreadSanitizer build for stress runs:
              # LIVERAID_BIN=$PWD/liveraid-tsan bash tests/integration.sh
```

`src/version.c` (not in git) holds the build number, the commit count; it is
looked at on every `make` and rewritten only when the count has changed.
The test binaries depend on every header in `src/`, so a header change
rebuilds them.

Dependencies: `libfuse3-dev`, `libisal-dev`, `gcc`, `make`, `pkg-config`.

## Tests

Unit tests live in `tests/`. Each module has its own binary except
`fuse_ops.c`, `main.c`, `import.c` and `log.c`, which the integration suite
covers through the mount; all are built and run by `make test`. Tests use a minimal header-only harness (`tests/test_harness.h`)
with no external test framework required.

| Binary | Source module(s) | What is tested |
|--------|-----------------|----------------|
| `tests/test_alloc` | `src/alloc.c` | `alloc_positions` / `free_positions`: sequential alloc, free with neighbor merging, extent reuse, first-fit skip, bump fallback; `alloc_take` at the high-water mark (with overflow refused), from the front, back and middle of an extent, and refused for positions in use; allocation at the end of the position space (refused past 2^32 - 1, given up to it, freed space below still used) |
| `tests/test_hash` | `src/lr_hash.c` | Insert, find, remove; bucket growth; same-bucket chain removal; known FNV-1a values |
| `tests/test_list` | `src/lr_list.c` | Insert-tail; remove from head, tail, middle, and sole element |
| `tests/test_state` | `src/state.c` + support | File and dir CRUD; `blocks_for_size`; position-index binary search (files with no blocks are not indexed); each placement policy's choice from made-up free-space figures (`state_place`: the floor, writers dividing a drive's weight, unusable drives, every drive below the floor, pfrd's cut points); round-robin drive selection; drives the caller has tried and drives that cannot be seen are passed over, and with every drive below `minfree` one still takes the file; the position index followed through growth, moves, new ranges and removal without a rebuild, and lookups with the index marked bad; the directory index agrees with a walk of the records through random inserts, removes and renames; records own their paths (`lr_file_new`, `lr_file_set_path`, `state_rename_tree` with a 3000-byte name, with and without the directory index); every record under a renamed directory moves; `state_rebuild_pos_indexes` builds every drive's index in one pass; `state_file_grow` in place, by moving (the old range reported) and near the end of the position space (up to `UINT32_MAX`, never past it, the file unchanged on `ENOSPC`, `EFBIG` past the most blocks) |
| `tests/test_metadata` | `src/metadata.c` + support | Save/load roundtrip (all 12 file fields, all dir fields); fresh-start with no content file; file records with missing fields (8 or 10 of 11) are skipped; free positions worked out from the records at load (a stored `drive_next_free` above the last file is lowered; a bad one is skipped); records with invalid or repeated paths skipped; the second of two overlapping files gets a range of its own; names containing `|`, newline or backslash; records longer than `PATH_MAX`; a damaged file is refused; the newest valid copy wins; a failed save is reported; blocksize mismatch and unknown drive refused; drive order change detected; parity-level headers persisted; an empty file's stale start does not move the high-water mark; a record whose block count disagrees with its size gets a range of its own, with both ranges recorded as suspect; a file without the `# liveraid content` first line is refused; the saved footer matches an independently computed CRC-32; random records (seeded: nested directories, names with any byte a name may hold, zero-length files, gaps between ranges, symlink targets with slashes) come back with every field; inode numbers kept by files, directories and symlinks through a rename, a save and a load, never handed out twice, and given afresh when missing, out of range or held twice (`state_check_inos`); a directory without a record gets a number from its path in a range of its own; directories to remove from drives that are back (`gone` lines): no repeats, dropped when the path is wanted again (a directory at or below it, a file or symlink below it, a directory renamed there), kept through a save and a load, bad lines skipped |
| `tests/test_config` | `src/config.c` | Valid configs; default values; all placement policies; parity levels and gap detection; error paths (no drives, no content, no mountpoint, bad blocksize, bad parity_threads, bad bitmap_interval); `drive_timeout` range, form and repeats; unknown directives (non-fatal); comments and blank lines; whole numbers only; repeats and collisions refused; `#` inside a path kept; a line longer than the buffer refused; a parity level outside 1-6, a line with a field missing and an unknown placement refused; 250 drives and 8 content paths load, one more of either is refused |
| `tests/test_journal` | `src/journal.c` + support | Flush drains the bitmap; flush, shutdown and scrub requests made while the worker is busy are handled at once rather than after the next sleep interval (prints expected `scrub:` lines on stderr); the split of positions across drain threads; a journal whose worker never started; bitmap file load (bad magic, bad size, another array's ID) and save (merges in-flight and stale, an empty file when clean, a position past 2^26 round trips); one scrub at a time; SIGUSR2 sent before the start and SIGUSR1 after are served by the signal thread, the second without waiting for the worker's interval, and teardown is prompt; a checkpoint saves the dirty positions in the bitmap file and leaves later ones in the intent log |
| `tests/test_parity` | `src/parity.c` + `src/journal.c` + support | Encoding matrix (coefficients independent of drive and level counts; every combination of up to np lost drives decodable for up to 8 drives and 6 levels, and sampled loss sets for 250 drives; the coefficients and one encoded block pinned, checked against a reference GF(2^8) multiply); recovery on real files with up to np of np + 2 drives lost for 3 to 6 levels, refused with one more; update and recovery on real files, including two drives lost; an unreadable or short block leaves parity untouched; partial last block; parity covers only a file's recorded size; zero parity blocks read back, recover and scrub as written; parity survives an added drive and level; stale positions are refused; recovery with any usable level; failed levels reported per level; `parity_check_levels`; an existing level is not recreated; scrub checks only levels in use; a failing level goes stale alone and is parked past the limit; resync writes a new level and waits for unreadable data; a flush is not held up by a writer that never stops; a full parity volume sets `nospace`; an unreadable parity block is a read error to a scrub and is rewritten by a repair; a scrub publishes its progress and stops when `scrub_cancel` is set; a repair that cannot write fixes nothing and counts an error; every level failing is reported; block checksums: the store keeps entries across a reopen, empties another array's and creates nothing read-only; touched sets per drive and for every drive, taken and put back; the drain stores the checksums of the blocks it computes from, sets aside a position where an untouched block no longer matches, and `parity_fix_position` restores it (two levels) or keeps it (one level); a scrub names a damaged block, a repair restores it, and parity or a checksum wrong alone is fixed; a block rebuilt from a damaged one is `LR_RECOVER_BAD`; while suspect a mismatch is taken as written, and a full repair clears it; unknown entries filled by a scrub |
| `tests/test_lock` | `src/lock.c` | The instance lock is exclusive; a second taker waits for a holder marked `stopping`; grace period for a holder that is exiting |
| `tests/test_intent` | `src/intent.c` + support | No log means a clean shutdown; replay of every record type, including a directory rename; a torn last line; a log from another generation is not replayed; sizes reconciled with the real files and allocators rebuilt; reset and close; replay from a checkpoint marker, across a marker whose content file was not written, and after compaction (dirty records included); replayed records keep their inode numbers and `next_ino` goes past them; `gone` records replayed, and dropped by a later record that wants the path again; `dirty` records carry their drive; a log from another boot, or with no boot line, sets `other_boot` |
| `tests/test_dcall` | `src/dcall.c` + support | Calls through a pool give the system call's result, data and errno; a call that does not finish (an open of a FIFO) gives up with `EIO` after the limit, the drive is hung and later calls fail at once, and when the call finishes it is closed and the drive is used again; `drive_timeout 0` makes calls in place; `dc_list_dir` through the pool and in place (every entry but `.` and `..` with its type, a listing larger than the first buffer, an empty directory, `ENOENT` and `ENOTDIR`), `dc_stat` follows a link where `dc_lstat` does not, `dc_fsync` on a directory and on a bad descriptor |
| `tests/test_rebuild` | `src/rebuild.c` + support | `cmd_rebuild` end to end on an array built on disk (config, markers, two drives, one level, content and empty bitmap files), offline as no daemon answers: lost files, a partial last block and a lost directory tree come back with contents, mode and mtime; a file that is there is skipped, and replaced from parity with `-o`; a position the bitmap file marks stale fails the file (exit status 1) and leaves the file that is there untouched (same inode, no temporary left), or nothing where it was gone; an unknown drive and a missing `-d` are refused |
| `tests/test_ctrl` | `src/ctrl.c` + support | The control socket on a one-drive state with no parity: the exact idle `status` line (CR stripped), `error unknown command` for an unknown command, an empty line and an over-long line, `error no parity configured`, `error no scrub is running`, an unknown drive and an over-long drive name refused, a reply over 4 KiB echoing a long `dir=` path comes back whole; four connections served at once, a fifth told `error busy: too many connections`, served again once one goes; `ctrl_stop` does not wait on clients that never send anything, and they get no reply |
| `tests/test_oom` | `src/metadata.c` + support | Replaces `malloc`, `calloc` and `realloc` (glibc lets a program; libc's own allocations, stdio's included, go through them) and makes each allocation of a `metadata_save` and of a `metadata_load` fail in turn: a failed save leaves the content file byte-identical with no temporary file, one that gets through writes the new state; a load either refuses or gives every record, never part of them. Not built with ASan, which replaces `malloc` itself |

### Unit test conventions

- Tests are self-contained: files they create go in a `mkdtemp` directory of
  their own (`test_path()` in `test_harness.h` gives a per-run one, removed at
  exit), so runs at once do not collide. No real drives, parity files, or FUSE
  mounts are needed.
- `make_config` helpers in each test file use `LR_PLACE_ROUNDROBIN` so
  drive-selection tests never call `statvfs` on real paths.
- Error-path tests (config validation failures, etc.) produce expected messages
  on stderr — this is normal and not a test failure.
- When adding a new source module, add a corresponding `tests/test_<module>.c`
  and a rule in the `Makefile` test section following the existing pattern.

### Integration tests

`tests/integration.sh` mounts a real liveraid filesystem under `/tmp/lrt/` and
exercises end-to-end behaviour. Prerequisites: `fusermount3` (`apt install fuse3`),
~500 MiB free in `/tmp`, and the binary built with `make`.

```bash
bash tests/integration.sh   # run from repo root
```

The script creates 4 data drives + 2 parity levels, runs 60 test sections, and
prints a `PASS`/`FAIL`/`SKIP` summary (about 12 minutes). A command that fails
outside a check ends the run (`set -e`): the ERR trap prints a `FAIL` line
with the script line, and the EXIT trap unmounts, stops the daemons and
still prints the summary. Each section calls
`wipe_data` to start clean; it also removes the drive markers
(`.liveraid-drive`), which `rm -rf DIR/*` would miss, and without which the
next array's mount is refused (another array's marker).

Things that bite when writing or running these tests:

- Do not rebuild `./liveraid` or edit `tests/integration.sh` while the suite
  is running (bash reads the script as it goes).
- `unmount_fs` waits for the daemon to exit; `fusermount3 -u` alone returns
  while it is still saving. `wipe_data` right after a bare `fusermount3 -u`
  would delete files the daemon is about to write.
- `sync FILE` does not reach `lr_fsync`; use `flush_parity FILE` (Python
  `os.fsync`) to make parity current.
- Wait for background work by polling the daemon log (`wait_log PATTERN`),
  not with a fixed sleep; after a signal use `signal_and_wait USR1|USR2
  PATTERN`, which waits for one more matching line (the result), and before
  a check that needs parity current, `flush_parity` rather than a sleep for
  the drain timer.
- A control socket path must be shorter than 108 bytes.
- Check a scrub with an anchored pattern that needs at least one position
  (`^done [1-9]\d* 0 errors=0$`, `check_clean_parity`): a scan of nothing
  is not clean parity. Check the mount with `is_mounted` (an exact match on
  `$MNT`). Use `skip` for a check the machine cannot run, never `pass`.
- Kill a daemon by pid. A process blocked on a FUSE request cannot be killed
  until the daemon is gone, and one waiting on a request the daemon has
  taken waits it out even through SIGKILL (`timeout` cannot end it). A test
  that stops a daemon (`SIGSTOP`) therefore starts a watchdog that resumes
  it, as section 54 does.

| # | Section | What is exercised |
|---|---------|-------------------|
| 1 | parity_threads=4 drain + scrub | Parallel drain (by fsync), SIGUSR2 repair (waited for in the log, `signal_and_wait`), 0 mismatches |
| 2 | rmdir | Empty-dir removal; ENOTEMPTY on non-empty |
| 3 | Rename across directories | Cross-dir rename; persistence across remount |
| 4 | 2-drive failure recovery | Simultaneous loss of 2 drives; transparent read via 2-level parity (fails if no file landed on either drive) |
| 5 | Offline rebuild | `liveraid rebuild` reconstructs 2 drives from parity (no mount; fails if no file landed on either drive) |
| 6 | Live rebuild + busy-file skip | Socket rebuild skips open files; rebuilds after close |
| 7 | Crash recovery (kill -9) | `bitmap_interval 3` config; bitmap saved before drain (pre-drain snapshot; the daemon is killed as soon as it is on disk, polled, not after a fixed sleep); persists after SIGKILL; parity at its positions, spoiled while unmounted, is right again after the remount's drain (a read-only scrub finds nothing) and the log says the bitmap was used |
| 8 | Multiple content paths | All paths written on save; secondary used when primary missing |
| 9 | Empty files | size=0 after create and after remount |
| 10 | Directory metadata | `chmod` + `utimens` on dirs set the requested values; the `dir` record is in the content file and answers after a remount although the backing directories were changed meanwhile |
| 11 | Socket scrub/repair | `scrub` and `scrub repair` commands return 0 mismatches via ctrl socket |
| 12 | Position reuse | A position freed by `unlink` below the high-water mark is given out again (first fit) |
| 13 | chown on files and dirs | uid/gid set immediately, saved in the records and kept across remount (skipped without a secondary group) |
| 14 | Symlinks | `ln -s` creates symlink; `readlink` returns target; `getattr` reports `S_IFLNK`, with atime and ctime equal to the nanosecond mtime; `readdir` lists symlink; persists across remount; `unlink` removes symlink without touching target; symlinks inside a renamed directory are re-keyed to the new path |
| 15 | xattr | `setxattr`/`getxattr`/`listxattr`/`removexattr` on files and dirs; `user.*` on a symlink gives `EPERM` (the kernel's refusal; section 51 reaches liveraid's symlink branches); skipped if underlying fs lacks xattr support |
| 16 | Placement policy smoke | `mostfree`, `lfs`, `pfrd`: 8 files readable + parity clean each (SIGUSR2 repair after an fsync) |
| 17 | Relocating growth | A file that grows by `write` or `truncate` and moves to new parity positions leaves clean parity at the old ones; files on the other drive at those positions still recover |
| 18 | Open handle across rename | Writes through a handle opened before a rename land in the renamed file's metadata; a new file under the old name is untouched; no file left busy for live rebuild, which rebuilds the renamed file from parity after its real file is removed; unlink while open removes the name at once, the handle keeps reading, writing and truncating, the directory can be removed meanwhile, and no hidden file is left in the content file or on a drive; hidden-form names cannot be created |
| 19 | Special characters in names | `\|`, newline and backslash in file, directory and symlink names (and symlink targets) survive a remount |
| 20 | Rename over an existing entry | Destination on another drive leaves no orphaned real file; parity still tracks a file renamed over a same-drive file; symlink-over-file and file-over-symlink leave one record per name |
| 21 | rmdir on directories that only look empty | Refused when the directory holds only symlinks, or files whose drive is missing |
| 22 | utimens on symlinks | Explicit mtime, atime-only update (mtime unchanged), and "now" |
| 23 | xattr across drives | A directory's attributes are copied to a new backing directory, read as the union, and set/removed on every drive; `XATTR_CREATE`/`XATTR_REPLACE`; `user.*` on symlinks reads empty and refuses writes (in the kernel); a file on a missing drive reads as no attributes |
| 24 | setuid/setgid | Cleared by write, truncate and open with `O_TRUNC` (setgid kept without group-exec); the content file records the cleared mode |
| 25 | Open with `O_TRUNC` | Truncating an existing file through `open` updates its size and parity positions; the other drive's file still recovers |
| 26 | Write path | 200 writes cause at most a handful of `security.capability` lookups (needs kernel support for `FUSE_CAP_HANDLE_KILLPRIV_V2`) |
| 27 | Background mount | Mounted without `-f`: `fsync` returns, parity is written, the control socket answers, a lost file recovers, and unmount saves the content file and leaves an empty bitmap |
| 28 | Parallel drain split | Drains of 1 to 12 dirty positions on 4 threads (5 on 4 used to crash); scrub clean |
| 29 | Empty file in range | A truncated file whose old start position lies inside another file's range does not hide that file from parity |
| 30 | Adding a data drive | Parity written for two drives still matches, and still recovers a file, after a third drive is appended; a file on the new drive recovers |
| 31 | Missing drive | Parity is left alone while a file is unreadable: fsync of another file changes nothing; a real change makes the position stale (reported, `EIO` on read, refused by live and offline rebuild, saved in the bitmap at unmount) and it is brought up to date when the data returns; a failed rebuild leaves the existing file untouched; a plain rebuild skips a file that is present |
| 32 | Truncate inside a block | Shrinking to a size that is not a block multiple updates parity for the cut block: the other drive's file still recovers and scrub is clean, also after growing back |
| 33 | `O_APPEND` handles | An mmap write through an append handle lands at its offset, not at the end; appends still append |
| 34 | fsync on a directory | `fsync` of a directory and of the root succeeds |
| 35 | One process per array | A second mount is refused; an offline rebuild refuses under a live mount whose socket is gone; a mount started right after `fusermount3 -u` waits for the old daemon and sees its last save |
| 36 | Control socket clients | Clients that hang up without reading do not kill the daemon; an idle client does not hold up unmount; a clean unmount leaves no log and an empty bitmap |
| 37 | Signals | SIGTERM unmounts and saves; SIGTERM/SIGINT right after an unmount does not cut the save short |
| 38 | Content file copies | Truncated first copy passed over and then repaired; newest copy wins; no usable copy, an unreadable copy, or parity without a content file refuse the mount and overwrite nothing; changed blocksize and renamed drive refused |
| 39 | Parity levels | A missing parity file is reported, not recreated, and recorded as out of use; the other level still recovers; the returning file is rewritten in full before use; an empty replacement file is filled; an added level is filled automatically; an unusable bitmap file and a changed drive order trigger a full rewrite |
| 40 | Directory rename | Into another parent with files on several drives; onto a non-empty directory (`ENOTEMPTY`), a file (`ENOTDIR`), an empty directory (replaced); result survives a remount |
| 41 | Crash, namespace | After `kill -9`: files created, deleted, grown and renamed since the last save, a renamed directory and a new symlink are as they were left; the mount reports the unclean shutdown; parity is clean after a flush and the recovered files rebuild from it; the log is gone after the next clean unmount |
| 42 | Short backing file | A real file cut short behind liveraid's back is read in full through the mount: the part the file cannot supply comes from parity, never a short count or zeros |
| 43 | Identity | `--help` touches nothing; the config's mountpoint is used; markers written on new drives; parity file and control socket are 0600 and parity has a header; the caller's umask is applied once; drives at each other's places and a mountpoint inside a data directory refuse the mount; an unmarked drive is read through parity and takes no new files; a rebuild refuses an unmarked plain directory, and with `init` marks and rebuilds it and takes the drive back; exchanged parity files refuse the mount; bitmap copies beside every content file, one is enough, none recomputes all parity |
| 44 | Namespace | A new drive's files and symlinks are adopted with parity; the content file's names and the marker cannot be created; an exclusive create over a stray says `EEXIST` and adopts it, a plain one truncates it; rmdir adopts untracked contents; the `import` command adopts files and symlinks, skips FIFOs, and adopts nothing twice; chmod 000 is reported while the real file stays 0600 and parity covers it; a directory's mtime moves on create; `O_DIRECT` works; untracked files are adopted after a crash, liveraid's own are not; nothing on a missing drive can be removed, changed or renamed (`EROFS`); a directory whose only copy is on a missing drive stays and is rebuilt |
| 45 | Positions | A file grows in place into the free positions after it (its record keeps its start) and recovers from parity; truncate and write past 2^32 blocks fail with `EFBIG` and change nothing; parity for a sparse file is holes and scrubs clean |
| 46 | Journal | An in-place write just before `kill -9` is found in the intent log and its parity recomputed at mount (scrub clean, the file recovers); `status` on an idle array and with a stale position; exit status 0 after a clean unmount, 2 when parity is left stale |
| 47 | Rebuild | `status` answers during a rebuild and a second long command gets `error busy`; a client that goes away stops its rebuild, which the next run finishes; a config with the drive at another directory is refused; 250-byte names rebuild live and offline; offline rebuild with no content file fails |
| 48 | Hung drive | A FIFO in place of a real file stands in for a drive that hangs: while the drain waits on it, create, write, rename, stat and readdir still answer; once it answers, parity is brought up to date (scrub clean) |
| 49 | `drive_timeout` | `drive_timeout 2`; a truncating open of a FIFO-backed file, under the file table lock, fails with `EIO` after 2 s and a create meanwhile waits no longer; while hung, a file on the drive reads through parity and a new file goes elsewhere; when the open finishes the drive is back; `fsync` and unmount finish while the drain waits on a hung drive (exit status 2) |
| 50 | `statfs` | `stat -f` on the mount reports the same block and inode counts as the one filesystem holding all four drives (counted once) |
| 51 | Deletes, shrinks, rebuild metadata | A delete, a shrink to a block boundary and one into a block leave parity clean and a sibling readable through parity; a rebuilt file gets back its mode and mtime; a rebuild straight after a write succeeds (it flushes first); `system.*` xattrs on a symlink reach liveraid (set and remove refused, get finds nothing); the record keeps a file's mode and mtime |
| 52 | Under load | `parity_threads 4`, two levels; three writers create, overwrite, truncate, rename and delete files (fsync now and then) while a scrub and a repair find nothing, a file whose real file is gone reads through parity and a live rebuild restores a lost one (the writers never touch those files' positions); every file a writer kept reads back as written and parity is clean after; an unmount during a scrub of a 16 GiB sparse file stops it, the client gets `error scrub stopped ... unmounting`, and the daemon exits within 5 s |
| 53 | Directory times, refusing drive | `utimens` with UTIME_OMIT for mtime keeps a directory's time and UTIME_NOW gives the current one, with no backing directory left (and the record holds the resolved time, not the markers); a drive whose backing directory refuses a new file (`EACCES`) is passed over for the other, parity clean |
| 54 | A FUSE drive that hangs and dies | d2 is a directory in a second liveraid mount (run as `/tmp/lrt/inner/inner-liveraid`, a link to the binary, so `lr_pids` does not count it; `inner_stop` in `on_exit` resumes, kills and unmounts it). Stopped (`SIGSTOP`, every call hangs), each of stat, read, listing, statfs, fsync of a directory, xattrs and create gives up after `drive_timeout 2` on its own; once hung nothing else waits, its file reads through parity, new files go elsewhere, an rmdir does not wait, `status` says `absent=d2 hung=d2`; resumed, it is taken back, and the directory removed while it was hung is removed from it; killed (`ENOTCONN`) and then an empty mountpoint, its file reads through parity at once; unmount within 5 s. A watchdog resumes the drive after 30 s, as a client waiting on a FUSE call the daemon has taken cannot be killed: a call without a time limit fails the timing check instead of hanging the run |
| 55 | Scale | 100,000 empty files in one directory (real files on the four drives, records added to the content file with a recomputed footer; modes are octal): `ls` and `ls -l` list them all, stat, create, rename and delete work, the unmount saves every record; mount < 10 s, `ls` < 10 s, `ls -l` < 20 s, the four operations < 2 s, unmount < 10 s; RSS under 10 kB per file (measured about 450 bytes) |
| 56 | Writes that fail | Level 1's parity file and data drive d4 are inside a second liveraid mount whose daemon runs with a soft `ulimit -f 256` and SIGXFSZ ignored, so writes there at or past 256 KiB fail with `EFBIG` (the kernel compares the position with the limit, whatever the file's size); `prlimit` lifts it. Over 1024 failed positions park level 1 (`parked=1`, logged with the error) and level 2 recovers a lost file; a write across the limit is cut short there (64 KiB of 128 land) and parity stays clean; a write past it fails and leaves the file as it was; once lifted the write works; the next mount rewrites level 1 in full and both levels scrub clean |
| 57 | Inode numbers | Files on several drives, directories, a symlink, a tree put on d3 and imported, and a directory only d2 holds: numbers unique, the root 1, `d_ino` from readdir equal to `st_ino`; the imported directories have record numbers, the bare one a number from its path (2⁶² and up); a file moved into another directory, a directory with a subdirectory and a file below it, and an imported directory keep their numbers through the rename; every number the same after a remount with names looked up in another order; after `kill -9`, files, directories and symlinks made since the last save keep theirs, the bare directory gets a record (adopted at the unclean mount), and a new file gets a number never used |
| 58 | Replace by rename under open | One process writes G and renames it over F in a loop (G on each drive in turn) while others open F: two readers check every read is one whole version, then two writers write through handles and a reader reads; nothing fails but `ESTALE` (at most 1 in 1000 opens: two renames racing one open), and parity scrubs clean afterwards (a write through a handle landed in the file the name gave) |
| 59 | Directories removed while a drive is missing | d1 moved away before the mount: `rm -r` of a directory whose files are elsewhere, `rmdir` of one that holds a file only d1 has, a directory rename, and an rmdir followed by a new mkdir all work, and the content file has the four `gone` lines; with d1 back at the next mount, what it held of the removed and moved directories is gone, the re-made directory stays, and the one holding the unknown file is left with a message; an rmdir with d1 missing followed by `kill -9` is replayed from the intent log and done when d1 is back |
| 60 | Block checksums | Four files on four drives sharing positions; `checksums=on`; a block damaged under one file: a scrub reports it (drive, file, offset) and writes nothing, a repair restores it on the drive and through the mount; a damaged block of k2 met by the drain while k3 is written at its position comes back from parity (two levels) with k3's new block kept; with a drive missing, a degraded read from a damaged block fails with `EIO` while the other blocks read, and a repair with the drive back restores it; after `kill -9` with the intent log's boot line changed, the checksums are suspect (status, content header), a repair takes a damaged block as written and makes them trusted again |

## Architecture

### Directory Layout

```
./
├── Makefile
├── liveraid.conf.example
├── tests/
│   ├── test_harness.h      # Minimal ASSERT / RUN / REPORT macros; test_path()
│   ├── test_alloc.c
│   ├── test_hash.c
│   ├── test_list.c
│   ├── test_state.c
│   ├── test_metadata.c
│   ├── test_config.c
│   ├── test_journal.c
│   ├── test_parity.c
│   ├── test_lock.c
│   ├── test_intent.c
│   ├── test_dcall.c
│   ├── test_rebuild.c
│   ├── test_ctrl.c
│   ├── test_oom.c          # replaces malloc: not built with the sanitizers
│   └── integration.sh
└── src/
    ├── main.c          # Entry point: arg parse, mountpoint checks, FUSE defaults,
    │                   # rebuild dispatch, instance lock, load → intent recovery →
    │                   # drive markers → parity level check → checkpoint,
    │                   # signals blocked (journal serves them), fuse_main
    ├── drive.h/c       # Array ID, drive markers (.liveraid-drive), missing drives,
    │                   # rebuild target checks, reserved names
    ├── dcall.h/c       # Per-drive call pools: drive calls made under state_lock,
    │                   # data block reads, getattr, listings and statfs give up
    │                   # after drive_timeout, and the drive is then treated as
    │                   # missing (hung)
    ├── import.h/c      # Adopting files and symlinks found on the drives but not
    │                   # in the content file
    ├── log.h/c         # stderr to syslog for a background mount
    ├── lock.h/c        # Instance lock (<content>.lock): one process per array
    ├── intent.h/c      # Intent log (<content>.log): namespace changes and dirty
    │                   # positions since the last checkpoint; replayed after an
    │                   # unclean shutdown
    ├── sums.h/c        # Block checksums (<content>.sums.N): CRC-64 per block
    ├── config.h/c      # INI-style config parser
    ├── state.h/c       # In-memory state, file table (lr_hash), file list (lr_list),
    │                   # dir table/list (lr_dir), directory index (dnode_table),
    │                   # drive selection, per-drive position index,
    │                   # state_rename_tree, state_rebuild_allocators, lr_thread_create
    ├── lr_hash.h/c     # Intrusive separate-chaining hash map (FNV-1a)
    ├── lr_list.h/c     # Intrusive doubly-linked list
    ├── alloc.h/c       # Per-drive parity-position allocator + free list
    ├── metadata.h/c    # Content-file load/save (atomic write, CRC32, generation;
    │                   # newest valid copy is loaded); record helpers shared with intent.c
    ├── fuse_ops.h/c    # FUSE3 high-level operation callbacks (incl. lr_do_symlink, lr_readlink,
    │                   # lr_getxattr, lr_listxattr, lr_setxattr, lr_removexattr,
    │                   # lr_fsyncdir); lr_request_exit / lr_shutdown
    ├── parity.h/c      # Parity file I/O, ISA-L encode/recover/scrub/repair wrappers;
    │                   # parity_check_levels (which levels may be used)
    ├── journal.h/c     # Dirty-position bitmap + background worker thread
    │                   # (parallel drain, checkpoint, stale positions, resync of
    │                   # levels not in use, scrub/repair on its own thread)
    ├── rebuild.h/c     # Drive rebuild from parity (live via socket; offline fallback)
    └── ctrl.h/c        # Unix domain socket control server (rebuild, scrub, repair)
```

### Core Concepts

**State Management**: `src/state.h` + `src/state.c` — `lr_state` owns all filesystem metadata: file table (`lr_hash`), ordered file list (`lr_list`), directory table and list (`lr_dir`), symlink table and list (`lr_symlink`), drive array (each `lr_drive` holds its own `lr_pos_allocator`), parity handle, the mask of parity levels in use (`parity_valid`), and three rwlocks.

**Locks**: `state_lock` guards the tables (read for lookups, write for changes). `write_lock` is held shared by a write from before its `pwrite` until its positions are marked dirty, and exclusively by anything that decodes from parity (read recovery, live rebuild) or needs writes to have finished marking (scrub, on a mismatch). `parity_lock` is held shared by the drain and resync per position and exclusively by scrub per position. Order: `parity_lock` → `write_lock` → `state_lock`. The first two prefer writers and must never be taken recursively. Any operation that changes a file bumps its `change_seq`. See INTERNALS.md "Locks".

**Namespace changes must be logged**: every FUSE operation that changes the file table, a file's size, positions or attributes, a directory record or a symlink must call the matching `intent_log_*` function before it releases `state_lock`. An operation that is not logged is lost if the daemon dies before the next content save, and can leave positions the allocator thinks are free under a file that exists.

**File Model**: Each `lr_file` stores vpath, drive index, real path on disk, size, parity position range `[pos_start, pos_start+block_count)`, mtime, mode, uid, gid, open_count and change_seq. The vpath and real path are heap strings at their own length: make records with `lr_file_new` / `lr_dir_new` / `lr_symlink_new`, free them with the matching `_free`, and change a file's path only with `lr_file_set_path` while it is out of the tables (or `state_rename_tree` / `state_move_symlink`); a rename frees the old strings, so read them only under `state_lock`. Open handles (`lr_fh_t`) hold a pointer to their `lr_file`, not a path, so they follow renames; a record removed from the namespace while handles are open is marked `unlinked` and freed on the last release.

**Directory Model**: Each `lr_dir` stores vpath, mode, uid, gid, and mtime. Persisted in the content file. Only directories that have been explicitly created or had a metadata operation applied are tracked; synthetic ancestor directories are not.

**Symlink Model**: Each `lr_symlink` stores vpath, target, mtime, uid, and gid. Metadata-only — no real file on any drive, no parity coverage. Persisted as `symlink|VPATH|TARGET|MTIME_SEC|MTIME_NSEC|UID|GID` records in the content file.

**Parity Engine** (`src/parity.c`):
- Uses Intel ISA-L: `gf_inv`, `ec_init_tables`, `ec_encode_data`, `gf_invert_matrix`
- `parity_gen_matrix` — Cauchy coefficients fixed per (parity level, drive index), so appending a drive or level keeps existing parity valid
- `parity_open(ph, cfg, must_exist)` — never creates the parity file of a level the array already had; a level that cannot be opened is left closed and the mount goes on
- `parity_check_levels` — decides which open levels may be used (`parity_valid`): not a new, replaced or returning file, and none after a drive-order change
- `parity_update_position(s, pos, v, &failed_levels)` — reads all drive blocks at a position, encodes, writes every open level; the caller holds `parity_lock` shared and not `state_lock`, which it takes itself only to find the blocks and lets go before reading them (`read_position`; `s->path_seq` catches a rename in between); safe from several threads; fails without writing when a block that should exist is unreadable; a parity write failure is reported per level
- `parity_recover_block` — multi-drive recovery via matrix inversion using any sufficient set of levels that are in use, current at that position and readable; refuses positions the journal reports stale (`LR_RECOVER_STALE`)
- `parity_scrub(s, result, repair, stop)` — full scan of the levels in use; if repair=1, rewrites mismatched blocks; positions waiting in the journal are counted as pending, not as mismatches; checks each block's checksum, and a repair restores a damaged block from parity
- `parity_update_position` returns `LR_UPDATE_SUSPECT` when an untouched block no longer matches its checksum; `parity_fix_position` (worker, `parity_lock` and `write_lock` exclusive) restores it from parity or keeps it as it is

**Block checksums** (`src/sums.c`): a CRC-64 per (drive, position) in `<first_content_path>.sums.N`, 0 = unknown. An entry and the parity at its position always describe the same bytes: only the drain writes them, from the buffers it computes parity from. `journal_mark_dirty_range(j, drive, start, count)` names the drive whose blocks changed (`LR_ALL_DRIVES` if not one), kept in the journal's per-drive touched sets; the drain takes them, computes checksums for touched drives and checks the others. `s->sums_suspect` (after a machine crash: intent log `# boot:` from another boot; content header `# checksums: suspect`) takes mismatches as changes until a full repair. See INTERNALS.md "Block checksums".

**Write-Back Journal** (`src/journal.c`): Dirty-position bitmap. Background worker wakes on a timer (every `min(5 s, bitmap_interval)`); `journal_mark_dirty_range` does NOT signal — drain is timer-driven so dirty positions are still present when the periodic save fires — but appends a `dirty` record to the intent log when it sets a clear bit. `fsync` (`lr_fsync`) and unmount call `journal_flush`, which wakes the worker and waits for the end of the batch the next swap takes (`swap_seq`/`done_seq`), not for an empty bitmap; file close does not flush (`lr_flush` is a no-op). Each batch is copied (`unsynced`, saved in the bitmap file) and its parity synced (`parity_sync`) before it counts as done. The worker keeps up the checkpoint and intent sync between positions during long drains (`worker_duties`). Requests made while the worker is busy set `wake_pending` so they are not lost. When `parity_threads > 1`, positions are collected into an array and divided across N threads (each with its own scratch vector). Positions the drain cannot update because data is unreadable are kept in a `stale` bitmap: retried after 60 s, doubling up to an hour while retries achieve nothing, and at once after a live rebuild, a drive coming back or room on a full parity volume; saved with the dirty bitmap (also at unmount), and reported by `journal_position_stale`. A parity write that fails makes only that level stale at that position (`journal_stale_levels`); a level with more than 1024 such positions is taken out of use. `ENOSPC` on parity sets `nospace`, which makes file growth fail with `ENOSPC` until the volume has room. Running out of memory for a dirty bit takes every level out of use (`journal_lost`). Levels not in use are rewritten in full by `resync_step`, a few positions per worker cycle. SIGUSR1/SIGUSR2 are blocked in every thread (`main`) and taken by a journal thread with `sigwait` (`journal_serve_signals`), which wakes the worker at once; a scrub requested by signal runs on its own thread. `journal_done` stops the signal thread, then the worker, then the scrub thread (the worker is what starts it). `fsync` does not mark positions dirty. The worker and control threads are started from the FUSE `init` callback, not `main`, through `lr_thread_create`.

**Locks**: `parity_lock` → `write_lock` → `state_lock` → `bitmap_lock` → intent log lock; the content save lock and the journal's `save_lock` come before `state_lock`. All three rwlocks prefer writers, so none may be taken shared twice by one thread: functions that take `state_lock` themselves (`metadata_save`, `journal_checkpoint`, `drive_mkdirs`, `drive_restore_dirs`, `import_untracked`, `parity_scrub`, `parity_update_position`) must be called with it not held. Do not call into a drive while holding `state_lock` where it can be avoided (a hung drive then stops the whole mount): copy what is needed, let go, then make the call; a rename bumps `s->path_seq` before it moves anything on a drive, for readers that opened a path found under the lock. A call into a data drive that must be made under `state_lock` goes through its pool (`dc_*` in `src/dcall.h`, same arguments and result as the system call, `EIO` after `drive_timeout`), and so does every data block read and any call made without the lock that a caller would otherwise wait on while the drive hangs (getattr's `lstat`, directory listings, statfs, fsyncdir, xattr reads, read-only opens); only I/O through a descriptor a program already has open is made in place; check `state_drive_absent` (missing or hung) before calling a drive (INTERNALS.md "Drive calls and `state_lock`").

**Checkpoint** (`journal_checkpoint(s)`): under `state_lock` (read) and `bitmap_lock`, render the content file (`metadata_build`), copy the out-of-date positions, and append a `gen` marker to the intent log; then, with neither held, write the bitmap file, then the content file, then rewrite the log to what follows the marker (`intent_compact`). Runs before serving, every `bitmap_interval` seconds (also during a long drain), and first at unmount. Keep that order: each file is only replaced once the one that makes it safe to replace is on disk.

**Intent Log** (`src/intent.c`): `<content_path>.log`, one CRC'd record per namespace change and per range of positions newly dirtied since the last checkpoint, with `gen` markers. Present at mount means the last shutdown was unclean: `intent_recover` replays what follows the marker of the loaded content generation, reconciles file sizes with the real files, rebuilds the allocators and marks the affected and logged positions dirty. `intent_sync` is sequence-based (`appended`/`synced`). Only records not yet synced when the machine itself went down can be missing.

**Shutdown** (`lr_shutdown` in `src/fuse_ops.c`): mark the lock `stopping`, checkpoint, stop the control server, flush and stop the journal, save again only if needed, remove the log, close parity. Exits with 2 (`LR_EXIT_DEGRADED`) when parity is left out of date, a level was parked, or the content file was not saved. `main` installs its own SIGTERM/SIGINT/SIGHUP handler; do not rely on libfuse's.

**Messages** (`src/log.c`): stderr; for a background mount (stderr is `/dev/null` in `lr_init`) a pipe and a thread pass every line to syslog (daemon, `liveraid`).

**Control Server** (`src/ctrl.c`): Unix domain socket at `<content_path>.ctrl` (mode 0600). Commands: `rebuild DRIVE [init] [dir=PATH]\n`, `rebuild-overwrite DRIVE [init] [dir=PATH]\n` (the client sends its config's directory for the drive; a different one is refused), `scrub\n`, `scrub repair\n`, `scrub-stop\n` (sets `scrub_cancel`; → `ok stopping` or `error no scrub is running`), `import [DIR]\n` (→ `done FILES SYMLINKS skipped=N`), `status\n` (→ `status levels=… valid=… parked=… resync=… dirty=… stale=… retry_in=… absent=… hung=… busy=… scrub=… scrub_pos=… parity_full=… checksums=…`). Each connection is served on its own thread (up to `LR_CTRL_CONNS`, 4); one long command (rebuild, scrub, import) at a time (`ctrl_claim`; others get `error busy: ...`), `status` and `scrub-stop` always. Replies go through `ctrl_send` (`MSG_NOSIGNAL`); a failed reply or a hung-up socket (`POLLHUP`, checked per block by `ctrl_cancelled`) cancels the command. A live rebuild reconstructs into a temp file and re-checks the file (`rebuild_same`: `change_seq`, `open_count`, positions) under the write lock before renaming; a block that cannot be recovered for a file that has since changed, moved or gone is a `skip … busy`, not a failure. At unmount (`ctrl_stop`) connections are shut for reading, the commands' last replies still go out (`MSG_DONTWAIT`), and after 2 s what is left is cut off.

### Key Data Structures

- `lr_state` (`state.h`) — root state object
- `lr_file` — file metadata: vpath, drive, size, parity positions, mtime, mode, uid, gid, open_count, change_seq
- `lr_dir` — directory metadata: vpath, mode, uid, gid, mtime
- `lr_symlink` — symlink metadata: vpath, target, mtime, uid, gid (no drive/parity)
- `lr_drive` — drive name, directory path, and per-drive `lr_pos_allocator`
- `lr_parity_handle` — parity file descriptors (`-1` for a level that could not be opened) + ISA-L encoding tables
- `lr_journal` — dirty, in-flight and stale bitmaps, per-level stale bitmaps, resync cursor, worker and scrub threads
- `lr_intent` — the open intent log
- `lr_dnode` / `lr_dchild` — directory index: per directory with records below it, their count and its children's names (`state_dir_below`, `state_dir_children`; insert/remove/rename keep it, so never edit the tables directly)
- `lr_pos_allocator` — sorted free-extent allocator; one per drive (embedded in `lr_drive`)

### Limits

- `LR_DRIVE_MAX = 250` — derived from GF(2⁸): drive *j* uses field element *j* and parity level *p* uses `LR_DRIVE_MAX + p`, so `LR_DRIVE_MAX + LR_LEV_MAX ≤ 256`
- `LR_LEV_MAX = 6` — maximum parity levels (Cauchy matrix over GF(2⁸))
- Block size: 256 KiB default, configurable, must be multiple of 64 bytes

## Configuration

Runtime configuration in `liveraid.conf` (example: `liveraid.conf.example`). Key directives:

```ini
data NAME DIR          # Register a data drive
parity 1 PATH          # Level-1 parity file (can recover 1 drive failure)
parity 2 PATH          # Level-2 parity (up to level 6; must be contiguous from 1)
content PATH           # Metadata file (list multiple for redundancy; newest valid copy is loaded)
mountpoint PATH        # FUSE mount point when none is given on the command line
blocksize 256          # Block size in KiB (default 256)
placement mostfree     # mostfree | lfs | pfrd | roundrobin
minfree 4096           # MiB; drives below it take new files only when all are (default 4096)
parity_threads 4       # Parallel threads for parity drain (default 1, max 64)
bitmap_interval 60     # Seconds between periodic bitmap+metadata saves (default 300)
drive_timeout 30       # Seconds a drive call may take before the drive counts as hung (0 = no limit)
```

## Usage

```bash
./liveraid -c liveraid.conf /srv/array        # Mount (background)
./liveraid -c liveraid.conf -f /srv/array     # Mount (foreground)
fusermount3 -u /srv/array                     # Unmount
kill -USR1 $(pgrep -f 'liveraid -c liveraid.conf')   # Trigger scrub (verify parity)
kill -USR2 $(pgrep -f 'liveraid -c liveraid.conf')   # Trigger repair (fix mismatched parity)
./liveraid rebuild -c liveraid.conf -d 1      # Rebuild drive 1's missing files from parity
./liveraid rebuild -c liveraid.conf -d 1 -o   # ... and replace the files that are present too
./liveraid rebuild -c liveraid.conf -d 1 -i   # ... into a plain directory without a marker
```

Files next to the first content path: `.lock` (instance lock), `.log` (intent
log, present while mounted), `.ctrl` (control socket). Next to every content
path: `.bitmap` (positions with out-of-date parity; empty when clean, never
removed). In every data directory: `.liveraid-drive` (drive marker). Parity
files begin with a 4096-byte header.
