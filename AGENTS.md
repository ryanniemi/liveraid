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
```

Dependencies: `libfuse3-dev`, `libisal-dev`, `gcc`, `make`, `pkg-config`.

## Tests

Unit tests live in `tests/`. Each module has its own binary; all are built and
run by `make test`. Tests use a minimal header-only harness (`tests/test_harness.h`)
with no external test framework required.

| Binary | Source module(s) | What is tested |
|--------|-----------------|----------------|
| `tests/test_alloc` | `src/alloc.c` | `alloc_positions` / `free_positions`: sequential alloc, free with neighbor merging, extent reuse, first-fit skip, bump fallback |
| `tests/test_hash` | `src/lr_hash.c` | Insert, find, remove; bucket growth; same-bucket chain removal; FNV-1a stability |
| `tests/test_list` | `src/lr_list.c` | Insert-tail; remove from head, tail, middle, and sole element |
| `tests/test_state` | `src/state.c` + support | File and dir CRUD; `blocks_for_size`; position-index binary search (files with no blocks are not indexed); round-robin drive selection |
| `tests/test_metadata` | `src/metadata.c` + support | Save/load roundtrip (all 11 file fields, all dir fields); fresh-start with no content file; file records with missing fields are skipped; allocator state persistence across save/load; names containing `|`, newline or backslash; records longer than `PATH_MAX`; a damaged file is refused; the newest valid copy wins; a failed save is reported; blocksize mismatch and unknown drive refused; drive order change detected; parity-level headers persisted |
| `tests/test_config` | `src/config.c` | Valid configs; default values; all placement policies; parity levels and gap detection; error paths (no drives, no content, no mountpoint, bad blocksize, bad parity_threads, bad bitmap_interval); unknown directives (non-fatal); comments and blank lines |
| `tests/test_journal` | `src/journal.c` + support | Flush drains the bitmap; flush, shutdown and scrub requests made while the worker is busy are handled at once rather than after the next sleep interval (prints expected `scrub:` lines on stderr); the split of positions across drain threads; a journal whose worker never started; bitmap file load (bad magic, bad size) and save (merges in-flight and stale, removes the file when clean); one scrub at a time |
| `tests/test_parity` | `src/parity.c` + `src/journal.c` + support | Encoding matrix (coefficients independent of drive and level counts; every combination of lost drives decodable); update and recovery on real files, including two drives lost; an unreadable or short block leaves parity untouched; partial last block; parity survives an added drive and level; stale positions are refused; recovery with any usable level; failed levels reported per level; `parity_check_levels`; an existing level is not recreated; scrub checks only levels in use; a failing level goes stale alone and is parked past the limit; resync writes a new level and waits for unreadable data |
| `tests/test_lock` | `src/lock.c` | The instance lock is exclusive; a second taker waits for a holder marked `stopping`; grace period for a holder that is exiting |
| `tests/test_intent` | `src/intent.c` + support | No log means a clean shutdown; replay of every record type, including a directory rename; a torn last line; a log from another generation is not replayed; sizes reconciled with the real files and allocators rebuilt; reset and close |

### Unit test conventions

- Tests are self-contained: they use `/tmp` for any files they create and clean
  up after themselves. No real drives, parity files, or FUSE mounts are needed.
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

The script creates 4 data drives + 2 parity levels, runs 42 test sections, and
prints a `PASS`/`FAIL` summary (about 8 minutes). Each section calls
`wipe_data` to start clean.

Things that bite when writing or running these tests:

- Do not rebuild `./liveraid` or edit `tests/integration.sh` while the suite
  is running (bash reads the script as it goes).
- `unmount_fs` waits for the daemon to exit; `fusermount3 -u` alone returns
  while it is still saving. `wipe_data` right after a bare `fusermount3 -u`
  would delete files the daemon is about to write.
- `sync FILE` does not reach `lr_fsync`; use `flush_parity FILE` (Python
  `os.fsync`) to make parity current.
- Wait for background work by polling the daemon log (`wait_log PATTERN`),
  not with a fixed sleep.
- A control socket path must be shorter than 108 bytes.
- Kill a daemon by pid. A process blocked on a FUSE request cannot be killed
  until the daemon is gone.

| # | Section | What is exercised |
|---|---------|-------------------|
| 1 | parity_threads=4 drain + scrub | Parallel bitmap drain, SIGUSR2 repair, 0 mismatches |
| 2 | rmdir | Empty-dir removal; ENOTEMPTY on non-empty |
| 3 | Rename across directories | Cross-dir rename; persistence across remount |
| 4 | 2-drive failure recovery | Simultaneous loss of 2 drives; transparent read via 2-level parity |
| 5 | Offline rebuild | `liveraid rebuild` reconstructs 2 drives from parity (no mount) |
| 6 | Live rebuild + busy-file skip | Socket rebuild skips open files; rebuilds after close |
| 7 | Crash recovery (kill -9) | `bitmap_interval 3` config; bitmap saved before drain (pre-drain snapshot); persists after SIGKILL; parity clean after remount |
| 8 | Multiple content paths | All paths written on save; secondary used when primary missing |
| 9 | Empty files | size=0 after create and after remount |
| 10 | Directory metadata | `chmod` + `utimens` on dirs persist across remount |
| 11 | Socket scrub/repair | `scrub` and `scrub repair` commands return 0 mismatches via ctrl socket |
| 12 | Position reuse | Parity position freed by `unlink` is reused by next allocation |
| 13 | chown on files and dirs | uid/gid set immediately and persists across remount |
| 14 | Placement policy smoke | `mostfree`, `lfs`, `pfrd`: 8 files readable + parity clean each |
| 15 | Symlinks | `ln -s` creates symlink; `readlink` returns target; `getattr` reports `S_IFLNK`; `readdir` lists symlink; persists across remount; `unlink` removes symlink without touching target; symlinks inside a renamed directory are re-keyed to the new path |
| 16 | xattr | `setxattr`/`getxattr`/`listxattr`/`removexattr` on files and dirs; symlink returns `EPERM`; skipped if underlying fs lacks xattr support |
| 17 | Relocating growth | A file that grows by `write` or `truncate` and moves to new parity positions leaves clean parity at the old ones; files on the other drive at those positions still recover |
| 18 | Open handle across rename | Writes through a handle opened before a rename land in the renamed file's metadata; a new file under the old name is untouched; no file left busy for live rebuild; unlink while open |
| 19 | Special characters in names | `\|`, newline and backslash in file, directory and symlink names (and symlink targets) survive a remount |
| 20 | Rename over an existing entry | Destination on another drive leaves no orphaned real file; parity still tracks a file renamed over a same-drive file; symlink-over-file and file-over-symlink leave one record per name |
| 21 | rmdir on directories that only look empty | Refused when the directory holds only symlinks, or files whose drive is missing |
| 22 | utimens on symlinks | Explicit mtime, atime-only update (mtime unchanged), and "now" |
| 23 | xattr across drives | A directory's attributes are copied to a new backing directory, read as the union, and set/removed on every drive; `XATTR_CREATE`/`XATTR_REPLACE`; symlinks read empty and refuse writes; a file on a missing drive reads as no attributes |
| 24 | setuid/setgid | Cleared by write, truncate and open with `O_TRUNC` (setgid kept without group-exec); the content file records the cleared mode |
| 25 | Open with `O_TRUNC` | Truncating an existing file through `open` updates its size and parity positions; the other drive's file still recovers |
| 26 | Write path | 200 writes cause at most a handful of `security.capability` lookups (needs kernel support for `FUSE_CAP_HANDLE_KILLPRIV_V2`) |
| 27 | Background mount | Mounted without `-f`: `fsync` returns, parity is written, the control socket answers, a lost file recovers, and unmount saves the content file and removes the bitmap |
| 28 | Parallel drain split | Drains of 1 to 12 dirty positions on 4 threads (5 on 4 used to crash); scrub clean |
| 29 | Empty file in range | A truncated file whose old start position lies inside another file's range does not hide that file from parity |
| 30 | Adding a data drive | Parity written for two drives still matches, and still recovers a file, after a third drive is appended; a file on the new drive recovers |
| 31 | Missing drive | Parity is left alone while a file is unreadable: fsync of another file changes nothing; a real change makes the position stale (reported, `EIO` on read, refused by live and offline rebuild, saved in the bitmap at unmount) and it is brought up to date when the data returns; a failed rebuild leaves the existing file untouched; a plain rebuild skips a file that is present |
| 32 | Truncate inside a block | Shrinking to a size that is not a block multiple updates parity for the cut block: the other drive's file still recovers and scrub is clean, also after growing back |
| 33 | `O_APPEND` handles | An mmap write through an append handle lands at its offset, not at the end; appends still append |
| 34 | fsync on a directory | `fsync` of a directory and of the root succeeds |
| 35 | One process per array | A second mount is refused; an offline rebuild refuses under a live mount whose socket is gone; a mount started right after `fusermount3 -u` waits for the old daemon and sees its last save |
| 36 | Control socket clients | Clients that hang up without reading do not kill the daemon; an idle client does not hold up unmount; a clean unmount leaves no log and no bitmap |
| 37 | Signals | SIGTERM unmounts and saves; SIGTERM/SIGINT right after an unmount does not cut the save short |
| 38 | Content file copies | Truncated first copy passed over and then repaired; newest copy wins; no usable copy, an unreadable copy, or parity without a content file refuse the mount and overwrite nothing; changed blocksize and renamed drive refused |
| 39 | Parity levels | A missing parity file is reported, not recreated, and recorded as out of use; the other level still recovers; the returning file is rewritten in full before use; an empty replacement file is filled; an added level is filled automatically; an unusable bitmap file and a changed drive order trigger a full rewrite |
| 40 | Directory rename | Into another parent with files on several drives; onto a non-empty directory (`ENOTEMPTY`), a file (`ENOTDIR`), an empty directory (replaced); result survives a remount |
| 41 | Crash, namespace | After `kill -9`: files created, deleted, grown and renamed since the last save, a renamed directory and a new symlink are as they were left; the mount reports the unclean shutdown; parity is clean after a flush and the recovered files rebuild from it; the log is gone after the next clean unmount |
| 42 | Short backing file | A real file cut short behind liveraid's back is read in full through the mount: the part the file cannot supply comes from parity, never a short count or zeros |

## Architecture

### Directory Layout

```
./
├── Makefile
├── liveraid.conf.example
├── tests/
│   ├── test_harness.h      # Minimal ASSERT / RUN / REPORT macros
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
│   └── integration.sh
└── src/
    ├── main.c          # Entry point: arg parse, rebuild dispatch, instance lock,
    │                   # load → intent recovery → parity level check → checkpoint,
    │                   # signal handlers, fuse_main
    ├── lock.h/c        # Instance lock (<content>.lock): one process per array
    ├── intent.h/c      # Intent log (<content>.log): namespace changes since the
    │                   # last content save; replayed after an unclean shutdown
    ├── config.h/c      # INI-style config parser
    ├── state.h/c       # In-memory state, file table (lr_hash), file list (lr_list),
    │                   # dir table/list (lr_dir), drive selection, per-drive position index,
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

**File Model**: Each `lr_file` stores vpath, drive index, real path on disk, size, parity position range `[pos_start, pos_start+block_count)`, mtime, mode, uid, gid, open_count and change_seq. Open handles (`lr_fh_t`) hold a pointer to their `lr_file`, not a path, so they follow renames; a record removed from the namespace while handles are open is marked `unlinked` and freed on the last release.

**Directory Model**: Each `lr_dir` stores vpath, mode, uid, gid, and mtime. Persisted in the content file. Only directories that have been explicitly created or had a metadata operation applied are tracked; synthetic ancestor directories are not.

**Symlink Model**: Each `lr_symlink` stores vpath, target, mtime, uid, and gid. Metadata-only — no real file on any drive, no parity coverage. Persisted as `symlink|VPATH|TARGET|MTIME_SEC|MTIME_NSEC|UID|GID` records in the content file.

**Parity Engine** (`src/parity.c`):
- Uses Intel ISA-L: `gf_inv`, `ec_init_tables`, `ec_encode_data`, `gf_invert_matrix`
- `parity_gen_matrix` — Cauchy coefficients fixed per (parity level, drive index), so appending a drive or level keeps existing parity valid
- `parity_open(ph, cfg, must_exist)` — never creates the parity file of a level the array already had; a level that cannot be opened is left closed and the mount goes on
- `parity_check_levels` — decides which open levels may be used (`parity_valid`): not a new, replaced or returning file, and none after a drive-order change
- `parity_update_position(s, pos, v, &failed_levels)` — reads all drive blocks at a position, encodes, writes every open level; the caller holds `state_lock` for reading (the drain does), so it is safe from several threads; fails without writing when a block that should exist is unreadable; a parity write failure is reported per level
- `parity_recover_block` — multi-drive recovery via matrix inversion using any sufficient set of levels that are in use, current at that position and readable; refuses positions the journal reports stale (`LR_RECOVER_STALE`)
- `parity_scrub(s, result, repair, stop)` — full scan of the levels in use; if repair=1, rewrites mismatched blocks; positions waiting in the journal are counted as pending, not as mismatches

**Write-Back Journal** (`src/journal.c`): Dirty-position bitmap. Background worker wakes on a timer (every `min(5 s, bitmap_interval)`); `journal_mark_dirty_range` does NOT signal — drain is timer-driven so dirty positions are still present when the periodic save fires. `fsync` (`lr_fsync`) and unmount call `journal_flush`, which wakes the worker and waits; file close does not flush (`lr_flush` is a no-op). Requests made while the worker is busy set `wake_pending` so they are not lost. When `parity_threads > 1`, positions are collected into an array and divided across N threads (each with its own scratch vector). Positions the drain cannot update because data is unreadable are kept in a `stale` bitmap: retried every 60 s and after a live rebuild, saved with the dirty bitmap (also at unmount), and reported by `journal_position_stale`. A parity write that fails makes only that level stale at that position (`journal_stale_levels`); a level with more than 1024 such positions is taken out of use. Levels not in use are rewritten in full by `resync_step`, a few positions per worker cycle. A scrub requested by signal runs on its own thread. `fsync` does not mark positions dirty. The worker and control threads are started from the FUSE `init` callback, not `main`, through `lr_thread_create`.

**Checkpoint** (`journal_checkpoint`): bitmap file, then content file, then intent-log reset, under one read hold of `state_lock`. Runs before serving, every `bitmap_interval` seconds at the start of a worker cycle (before the swap, so the saved bitmap has the positions about to be drained), and first at unmount. Keep that order: each file is only replaced once the one that makes it safe to replace is on disk.

**Intent Log** (`src/intent.c`): `<content_path>.log`, one CRC'd record per namespace change since the last checkpoint. Present at mount means the last shutdown was unclean: `intent_recover` replays it, reconciles file sizes with the real files, rebuilds the allocators and marks the affected positions dirty. In-place overwrites after the last bitmap save are the one thing not recorded anywhere.

**Shutdown** (`lr_shutdown` in `src/fuse_ops.c`): mark the lock `stopping`, checkpoint, stop the control server, flush and stop the journal, save again only if needed, remove the log, close parity. `main` installs its own SIGTERM/SIGINT/SIGHUP handler; do not rely on libfuse's.

**Control Server** (`src/ctrl.c`): Unix domain socket at `<content_path>.ctrl`. Commands: `rebuild DRIVE\n`, `rebuild-overwrite DRIVE\n`, `scrub\n`, `scrub repair\n`. Replies go through `ctrl_send` (`MSG_NOSIGNAL`; a dead client cancels the command). A live rebuild reconstructs into a temp file and re-checks the file (`change_seq`, `open_count`, positions) under the write lock before renaming.

### Key Data Structures

- `lr_state` (`state.h`) — root state object
- `lr_file` — file metadata: vpath, drive, size, parity positions, mtime, mode, uid, gid, open_count, change_seq
- `lr_dir` — directory metadata: vpath, mode, uid, gid, mtime
- `lr_symlink` — symlink metadata: vpath, target, mtime, uid, gid (no drive/parity)
- `lr_drive` — drive name, directory path, and per-drive `lr_pos_allocator`
- `lr_parity_handle` — parity file descriptors (`-1` for a level that could not be opened) + ISA-L encoding tables
- `lr_journal` — dirty, in-flight and stale bitmaps, per-level stale bitmaps, resync cursor, worker and scrub threads
- `lr_intent` — the open intent log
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
mountpoint PATH        # FUSE mount point
blocksize 256          # Block size in KiB (default 256)
placement mostfree     # mostfree | lfs | pfrd | roundrobin
parity_threads 4       # Parallel threads for parity drain (default 1, max 64)
bitmap_interval 60     # Seconds between periodic bitmap+metadata saves (default 300)
```

## Usage

```bash
./liveraid -c liveraid.conf /srv/array        # Mount (background)
./liveraid -c liveraid.conf -f /srv/array     # Mount (foreground)
fusermount3 -u /srv/array                     # Unmount
kill -USR1 $(pidof liveraid)                  # Trigger scrub (verify parity)
kill -USR2 $(pidof liveraid)                  # Trigger repair (fix mismatched parity)
./liveraid rebuild -c liveraid.conf -d 1      # Rebuild drive 1's missing files from parity
./liveraid rebuild -c liveraid.conf -d 1 -o   # ... and replace the files that are present too
```

Files next to the first content path: `.lock` (instance lock), `.log` (intent
log, present while mounted), `.bitmap` (positions with out-of-date parity),
`.ctrl` (control socket).
