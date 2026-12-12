# LiveRAID Internals

Implementation reference for contributors and advanced users. For installation,
configuration, and operational procedures, see [README.md](README.md).

## How It Works

### Namespace

The virtual filesystem merges all data drives. Files are looked up by their
virtual path (e.g. `/movies/foo.mkv`) in an in-memory hash table. Directories
are synthesized: a virtual directory exists for any path prefix that appears in
the file table. Symlinks are metadata-only entries stored in a separate
in-memory hash table and list; they occupy no real files on any drive and have
no parity coverage.

### File placement

When a file is created, a drive is chosen according to `placement_policy`:
- **mostfree**: pick the drive with the most free bytes (`statvfs`) — default
- **lfs**: least-free-space; fill the fullest drive first
- **pfrd**: probabilistic weighted by free space; a drive with 2× the free space is 2× as likely to be chosen
- **roundrobin**: cycle through drives in config order

`state_pick_drive_except(s, skip)` considers only drives that are present,
not mounted read-only, whose `statvfs` succeeds and that the caller has not
already tried; it gathers those figures and `state_place` (no I/O, unit
tested) makes the choice from them. Drives with less free space than `minfree` (at least one
block) are left out unless all are, in which case the one with the most free
space wins. `mostfree` and `pfrd` weigh free space as `free / (1 + writers)`,
where `lr_drive.writers` counts the handles open for writing on the drive
(kept by open, create and release under `state_lock`). `lr_create` and
`lr_mkdir` try the next choice when the real `open`/`mkdir` fails with
`EROFS`, `ENOSPC`, `EDQUOT`, `EACCES`, `EPERM`, `ENOENT` or `EIO`, and report
the first such error once every drive has been tried.

The file is stored entirely on that drive. Its real path is
`<drive_dir>/<virtual_path>`. The real file is created with `O_EXCL`; an
existing real file there is adopted (see [Adoption](#adoption)) rather than
taken over as a new, empty file.

Real files get the requested mode with the owner read and write bits added,
backing directories the owner `rwx` bits (`real_file_mode`,
`real_dir_mode`), so parity can always read them. The record keeps the mode
that was asked for, and `getattr`/`readdirplus` report it (the kernel checks
access against it: `default_permissions`). When the daemon runs as root, new
files and directories are given to the caller (`fchown`/`lchown` from
`fuse_get_context`). A backing directory made on another drive takes the
owner and mode of the directory's record, or of its copy on another drive.

### Parity positions

Each data drive has its own independent position namespace. Position *K* on
drive *D* represents block *K* of that drive's files; position numbers on
different drives are unrelated and may overlap. A file on drive *D* assigned
parity positions [S, S+N) occupies blocks S through S+N-1 in drive *D*'s
namespace. The parity computation uses all drives' data at the same position *K*:
drives with no file at position *K* contribute a zero block.

```
parity[level][K] = ec_encode_data over { drive[0][K], drive[1][K], …, drive[nd-1][K] }
```

The weight of drive *j* in parity level *p* is `1 / ((250 + p) XOR j)` in
GF(2⁸) (`parity_gen_matrix`): a Cauchy matrix with the parity levels on
250–255 and the drives on 0–249 (`LR_DRIVE_MAX` = 250). Any *np* lost drives
can be solved for, and a weight depends only on the level and the drive's own
index, never on how many drives or levels are configured. Appending a data
drive (it holds nothing, so it contributes zeros) or a parity level therefore
leaves every existing parity block valid. Reordering the `data` lines, or
removing one that is not the last, does not: it changes the drives' indices,
so all parity must be recomputed. The content file lists the drives in config
order (`# drive_next_free:` lines); `metadata_load` compares that order with
the config and sets `drive_order_changed`, on which `parity_check_levels`
takes every level out of use until it has been rewritten (see
[Parity levels in use](#parity-levels-in-use)).

A position index per drive (binary search in `state_find_file_at_pos`) maps
a position to the file occupying it: a sorted array of the files that have
blocks. It is built from the file list at load (`state_rebuild_pos_index`)
and then kept up to date entry by entry: `state_index_update` after a file's
range changes (a length change in place edits the entry; a move or a new
range is a remove and a sorted insert), `state_index_remove` when a file
gives its positions up. A create (no blocks yet) and a rename (same range)
do not touch it. If memory runs out the drive's index is marked bad
(`pos_index_bad`) and lookups scan the file list until a rebuild succeeds; a
rebuild allocates the new array before freeing the old one. A file with no
blocks has start 0, which means nothing.

Each drive has its own sorted free-extent allocator. Positions are allocated
first-fit from free extents, falling back to the per-drive `next_free`
high-water mark. Freed ranges are merged with neighbors; a range freed up
to the mark lowers it. Only the mark is saved (`# drive_next_free:`): at
load the free extents are worked out from the records
(`state_rebuild_allocators`: every gap between files below the mark), so a
free range can never overlap a file's.

A file grows (`state_file_grow`, called by `file_grow_positions` from write
and truncate, which first refuses while a parity volume is full) in place when
the positions right after its range are free: `alloc_take` takes them from
the high-water mark or from a free extent, and only they need parity.
Otherwise it moves: its range is freed, a new one allocated (it may reuse the
old one), and both are marked dirty; if no range is left the old one is taken
back and the call fails with nothing changed. A file can have at most
2³² − 2 blocks (positions are 32-bit and `UINT32_MAX` is the failure value):
`truncate` beyond that fails with `EFBIG` before the real file is touched;
a growing truncate that finds no positions puts the real file back to its
old size and fails with `ENOSPC`; a write past what the file's positions can
cover is cut back to them (the real file too), returning a short count, or
the error when nothing of it fits.

`metadata_load` does not trust a record whose block count disagrees with its
size, whose range runs past position 2³² − 1, or whose range overlaps that
of a file before it (by position) on the same drive: its stored range is
marked suspect, and once the free extents are worked out the file gets a
new range, all of it dirty (`state_add_recover_dirty`; an offline rebuild
treats these positions as stale). A file with no blocks never moves the
high-water mark. A record whose path the mount could not have made
(`metadata_vpath_ok`: not starting with `/`, or with an empty, `.` or `..`
name; joined to a drive's directory it would name something outside it),
or that repeats a path already loaded, is skipped with a message, and a
skipped file's range is marked suspect too. Intent replay skips such
records the same way.

Because files on different drives share a position namespace, multiple drives
may have data at the same position K simultaneously. The parity file therefore
needs capacity equal to `max(drive[d].next_free) × block_size` — at least the
data on the single largest drive, not the total across all drives, and more
when a drive holds many small files (one position each at least) or files
that were relocated while growing (the gap they leave is reused only by
files that fit). See the
[Storage overhead](README.md#storage-overhead) section in README.md for
guidance on parity capacity planning and block size selection.

### Write-back journal

The following operations mark parity positions dirty:

| Operation | Positions marked dirty |
|-----------|------------------------|
| `write` | Blocks touched by the write, plus any newly allocated blocks |
| `truncate` (grow) | Newly allocated blocks |
| `write` / `truncate` growth in place | Only the new blocks |
| `write` / `truncate` growth that relocates the file | All blocks at the old positions (so parity there no longer includes the file) and all blocks at the new positions |
| `truncate` (shrink) | Freed blocks (so they are zeroed in parity), and the new last block when the cut falls inside it (the bytes after the cut are now zeros) |
| `open` or `create` with `O_TRUNC` on an existing file | All blocks the file occupied (the open empties the real file, so they are freed) |
| `unlink` | All blocks the deleted file occupied |

A write holds `write_lock` shared from before its `pwrite` until its
positions are marked dirty, so nothing that takes `write_lock` exclusively (a
recovery, a scrub's check of a mismatch) can see data that has changed without
also seeing the dirty mark (see [Locks](#locks)).

Dirty positions are recorded in a per-bit bitmap (one bit per position).
`journal_mark_dirty_range(j, drive, start, count)` names the drive whose
blocks changed (`LR_ALL_DRIVES` when it is not one drive's) and also records
the positions in that drive's *touched* set (see
[Block checksums](#block-checksums)). It appends a
`dirty|START|COUNT|DRIVE` record to the intent log, under `bitmap_lock`, when
the range sets a bit that was clear in the bitmap or in the drive's touched
set (one already set is in the log since the last checkpoint, or in the
bitmap file that checkpoint saved). A background worker thread wakes on a
timer (default every 5 seconds, or sooner if `bitmap_interval` is shorter).
On each wake-up it:

1. runs the checkpoint if the save interval has elapsed (see
   [Checkpoint and crash recovery](#checkpoint-and-crash-recovery));
2. syncs the intent log (`intent_sync`);
3. atomically swaps out the current bitmap (`swap_seq` counts the swaps),
   keeps a copy of it (`unsynced`), and drains it;
4. syncs the parity files (`parity_sync`: `fdatasync` of every open level);
   only then are the batch's positions dropped from what a bitmap save
   writes (`unsynced` is freed), the cycle recorded as done (`done_seq`),
   and flush waiters woken;
5. writes a few positions of any parity level that is being rewritten in
   full (`resync_step`, see [Parity levels in use](#parity-levels-in-use)),
   and goes round again without sleeping while that has more to do.

While a batch is drained the worker keeps up its duties between positions
(`worker_duties`): the checkpoint when it falls due, and the intent-log sync
every `interval_ms`. With several drain threads the worker drains chunk 0
itself and then waits for the others in one-second steps, doing the same. So
a drain longer than `bitmap_interval` does not delay the save.

A failed `fdatasync` means writes to that level since the last sync may be
lost: every position of the batch is made stale on that level (the per-level
record below; a position stale on every level already stays so).

`journal_mark_dirty_range` does not signal the
worker; drain is timer-driven so that dirty positions are still in the bitmap
when the periodic save fires. Explicit flushes — `fsync` (`lr_fsync` →
`journal_flush`) and unmount — wake the worker directly. A flush waits for
the end of the batch the next swap takes (`done_seq` ≥ the `swap_seq` at
the call + 1): every position dirty at the call is in that batch or in the
one being drained. It does not wait for positions dirtied after the call, so
a steady writer elsewhere cannot hold it up. Closing a file does not flush:
`lr_flush` does no parity work (for a writer it closes a duplicate of the
real descriptor, so an error the backing filesystem reports only at close
reaches the program), and parity for a just-closed file becomes current at
the next timer drain. The worker's timed waits use condition variables on
`CLOCK_MONOTONIC`, and its intervals and retry times monotonic seconds
(`mono_s`), so setting the wall clock neither stalls nor rushes them. A flush, scrub, repair or stop request made while the
worker is busy sets `wake_pending`, which the worker checks before sleeping,
so the request is handled at once instead of after the next timeout.

If memory runs out recording a dirty position (`bm_set` cannot grow a
bitmap), nothing says where it is: `journal_lost` clears `parity_valid` at
once, so recovery uses no level, and the worker restarts the resync of every
level from position 0 and saves the content file. If there is no memory for
the scratch blocks at start the worker says so, and every batch becomes
stale; if there is none for the batch copy the batch is put back and a
waiting flush keeps waiting.

If `parity_threads` is 1 (default), dirty positions are processed serially.
If `parity_threads` is greater than 1, the dirty positions are collected into
an array and divided into contiguous chunks whose sizes differ by at most one
(`journal_chunk`; never more chunks than positions); each chunk is handled by
a separate thread, each with its own scratch vector. For each position
`drain_position` takes `parity_lock` shared and calls
`parity_update_position`, which takes `state_lock` itself, only to find the
blocks (below). If there is no memory for the scratch blocks
the batch is not dropped: its positions become stale (below).

The worker thread and the control-socket thread are created in the FUSE
`init` callback (`lr_init`), not in `main`. Without `-f`, `fuse_main` forks
into the background before serving requests, and a thread created before
that fork exists only in the parent, which exits. `main` therefore only sets
the journal up (`journal_init`, loading any crash bitmap) and binds the
control socket (`ctrl_open`), so failures are still reported on the terminal;
`journal_start` and `ctrl_start` create the threads. If the mount never comes
up, `journal_flush` returns at once and `journal_done` leaves the crash
bitmap on disk for the next mount.

`parity_update_position` reads one block from each data drive at the given
position (zero-filling when no file covers that position), calls
`ec_encode_data(block_size, nd, np, gftbls, data, parity)` using the
precomputed Cauchy GF tables, and writes the resulting parity blocks to every
parity file that is open, whether or not the level is currently in use.

A data block is read (`block_src_read`) only as far as the record says it
holds (the last block of a file stops at its recorded size, the rest is
zeros), so parity describes what a rebuild writes back even when the real
file has more. A block that `lseek(SEEK_DATA)` shows to be all hole is zeros
without being read. `parity_write_block` keeps a block of zeros as a hole:
it punches the first `block_size - 1` bytes (`FALLOC_FL_PUNCH_HOLE |
KEEP_SIZE`) and writes the last byte, which keeps the block inside the file
(a block past the end reads as never written); where punching is not
supported the zeros are written. `parity_update_position` returns -1 only
when the data could not be read (nothing is written then); parity files
whose write failed are reported per level through `failed_levels`.

**Reads without the lock.** The drain, the resync and the scrub read the
data drives with `state_lock` let go, so that a drive that hangs holds up
the thread reading it and nothing else (before, the reader held the lock,
the next writer queued behind it, and with writer preference so did every
lookup: the whole mount stopped). `read_position` takes the lock (shared)
to find each drive's block (`block_src_find`: a copy of the real path, the
offset and the bytes the record covers), lets go, and reads them
(`block_src_read`). What a position holds can change in between. A write,
a truncate, an unlink and a move of a file's positions each mark the
position dirty when they are made, so parity computed from the older bytes
is redone at the next drain. A rename does not, and a new file could then
be at the old path: every rename bumps `s->path_seq` before it moves
anything on a drive, and the reads count only if it has not changed by the
time they are done (a file opened before the bump is the one that was
found). A read that fails is looked up again: if the block has moved
(rename, truncate, unlink) all are read again, if not it is unreadable.
After three tries the blocks are read under the lock, which cannot be
raced. Recovery (`parity_recover_block`, for reads from a missing drive and
the live rebuild) still reads under the lock.

On unmount `journal_flush` kicks the worker and blocks until the batch that
holds the last dirty positions has been written and synced. Parity is
therefore consistent with the data at rest after a clean unmount, except at
positions the drain could not update (below); those make the process exit
with status 2 (`LR_EXIT_DEGRADED`), as do a parked level and a content file
that could not be saved.

#### Stale positions

`parity_update_position` writes nothing and fails when a block that the
position index says exists cannot be read in full: the drive is missing, the
read fails, or the real file is shorter than its recorded size. Encoding such
a block as zeros would replace the only description of it (the old parity)
with one that says it was never there.

The worker clears a position's bit in the batch it is draining only when the
update succeeds. Bits left over move to a second bitmap, `stale`:

- `journal_flush` waits for the attempt, not for success, so `fsync` and
  unmount do not block on a missing drive.
- Stale positions are retried after 60 s (`LR_STALE_RETRY_S`); a retry that
  leaves at least as many stale doubles the wait, up to an hour
  (`LR_STALE_RETRY_MAX_S`), and one that gets some done resets it. They are
  retried at once when a live rebuild finishes (`journal_retry_stale`), when
  a missing drive comes back, and when a full parity volume has room again.
  A timed retry is not started while an `fsync` is waiting.
- They are saved with the dirty bitmap, including at unmount, and loaded as
  dirty positions by the next mount.
- `journal_stale_levels(pos)` returns `JOURNAL_ALL_LEVELS` for a position
  that is dirty, in the batch being drained, or stale; `journal_position_stale`
  is the yes/no form. `parity_recover_block` returns `LR_RECOVER_STALE` for
  such a position instead of decoding with parity that no longer matches the
  surviving data.
- The count is logged when it changes (`journal: WARNING: parity is stale at N
  position(s)…`, `journal: parity is current again at all positions`).

A parity *write* that fails is a different case: the data was read, and the
other levels were written. Only the level that failed is out of date at that
position. Each level has its own bitmap for this (`lvl_stale[p]`), which
`journal_stale_levels` reports as a mask, so recovery at that position uses
the remaining levels; the position also goes into `stale` so it is retried
and saved. A level with more than `LR_LEVEL_FAIL_MAX` (1024) such positions
is *parked* (`park_failing_levels`): its bit is cleared from `parity_valid`,
its per-position record is dropped, the reason (`errno`) is logged, and it is
rewritten in full at the next mount. This is what a full parity volume or a
parity file past the filesystem's size limit looks like.

A write that fails with `ENOSPC` or `EDQUOT` also sets `ph->nospace`. While
it is set `file_grow_positions` refuses (`ENOSPC`), so no file takes on data
that parity cannot cover; overwrites within a file's positions go on. The
worker checks every 60 s (`parity_has_space`: `fstatvfs` of each open level,
at least 64 MiB plus 16 blocks free) and, once every volume has room, clears
the flag and retries the stale positions.

`fsync` does not mark the file's own positions dirty (writes already have):
recomputing parity that is current gains nothing, and while a drive is
missing it would turn every fsynced position that drive shares into a stale
one.

### Parity levels in use

Having a parity file open is not the same as being able to trust it. A file
may be new, may have been replaced, may have been away while the array
changed, or may have been computed for a different drive order. `lr_state`
keeps a mask, `parity_valid` (bit *p* = level *p+1*), of the levels that
match the data everywhere except at positions the journal knows about. Only
those levels are used by `parity_recover_block` and checked by `parity_scrub`.

The mask is persisted as two content-file headers: `# parity_levels: N` (how
many levels the array had) and `# parity_valid: L1 L2 …` (which were in use).
At mount, in this order:

1. `parity_open(ph, cfg, must_exist)` opens each configured level. For the
   lowest `must_exist` levels (the number the content file says the array
   had; 0 for a new array) it does not pass `O_CREAT`. A level that cannot be
   opened is left at `fds[i] = -1` and reported; the mount goes on without it.
2. `parity_check_levels` computes the mask. For a new array every open level
   is valid. Otherwise it starts from the loaded mask and drops a level that
   is not open, a level whose file is empty although the array holds data (a
   replaced disk), and every level when the drive order has changed. A level
   the config has gained is absent from the loaded mask already.
3. An unusable bitmap file clears the whole mask: which positions were stale
   is not known.
4. The content file is saved (`journal_checkpoint`) before the filesystem is
   served, so a level that is away today is on record as out of use before
   the first write it will miss.

Every open level, valid or not, is written by the drain, so a level never
falls further behind while it waits.

**Resync.** `resync_step` runs in the journal worker between drains while any
open level is not valid. It walks positions 0…`max(next_free)` in chunks of
`LR_RESYNC_CHUNK` (32), calling `parity_update_position` on each (under
`parity_lock` shared), which writes all levels.
Positions dirtied behind the cursor are handled by the normal drain. When the
walk ends, the levels that were being written are set in `parity_valid`,
logged (`parity level(s) N written in full and in use`), and the content file
is saved. A level whose write fails during the walk is dropped from it and
tried again at the next mount. If a position's data cannot be read the walk
stops and starts again from 0 after `LR_STALE_RETRY_S`; a new level cannot be
completed while a drive is missing. The cursor is not persisted: an unmount
starts the walk over.

**Memory of a missing level.** If the content file has no usable copy but a
parity file holds data, `main` refuses to start: a new empty array would
write zeros over parity that still describes the files on the drives.

### Locks

| Lock | Shared holders | Exclusive holders |
|------|----------------|-------------------|
| `parity_lock` | drain and resync, per position | scrub, per position |
| `write_lock` | `lr_write2`, from before `pwrite` until the dirty mark | read recovery (`recover_range`), live rebuild of one file, scrub's re-check of a mismatch |
| `state_lock` | lookups, drain, recovery, saves | anything that changes the file table |

Order: `parity_lock` → `write_lock` → `state_lock`, then the journal's
`bitmap_lock`, then the intent log's lock. A checkpoint takes the content
save lock (`metadata_save_lock`) and the journal's `save_lock` before
`state_lock`; nothing takes them while holding `state_lock`.

All three rwlocks are created with writer preference
(`PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP`). Their shared holders are
constant (drain threads take `state_lock` per position with no gap between
holds; writers take `write_lock`), and with the default, which lets new
shared holders in ahead of a waiting exclusive one, an exclusive holder (a
scrub, a recovery, every create, write and rename for `state_lock`) would
wait out a whole parallel drain. With writer preference a thread that takes
one of them shared a second time deadlocks behind a waiting writer, so none
is ever taken recursively: functions that take `state_lock` themselves
(`metadata_save`, `journal_checkpoint`, `drive_mkdirs`, `drive_restore_dirs`,
`import_untracked`, `parity_scrub`, `parity_update_position`) are called
with it not held.

**Drive calls and `state_lock`.** A call into a drive made while holding
`state_lock` stops the whole mount if the drive hangs. The drain, resync
and scrub read without it (above); `getattr` copies what the record says,
lets go, then `fstat`s, `lstat`s or probes the drives for a backing
directory (`backing_dir_stat`, which needs no lock: the drives' directories
do not change while mounted); the xattr getters resolve the name under the
lock (`path_kind`) and ask the drive after; `readdir` `lstat`s the files and
lists the backing directories after it. What still calls a drive under the lock: the
operations that change something (create, mkdir, rmdir, rename, truncate,
chmod, chown, utimens, setxattr, removexattr, and open with `O_TRUNC`) do
their drive call under the write lock so that the table change and the disk
change stay together; `release` `fstat`s under it; a write records the new
size under it (its `fstat` is made before, and again under the lock only if
the file changed in between); placement `statvfs`es the drives under it; the
live rebuild renames its file into place and a live import adopts under it;
and recovery reads under the read lock.

Those calls, and every data block read (drain, scrub, recovery), go through
the drive's call pool (`src/dcall.c`, `dc_*` with the system call's
arguments and result) so that none of them can wait without limit. So do
the calls made without the lock that a caller would otherwise wait on for
as long as the drive hangs: the real file's `lstat` in getattr (and in
readdir-plus), the backing directories' `lstat`, a listing of a backing
directory (`dc_list_dir` reads it whole in the pool and hands back the
names with their types), statfs's `stat` and `statvfs`, fsyncdir's open and
`fsync` (the directory is closed in place: that writes nothing back), the
xattr reads, read-only opens, and the marker check the journal worker makes
of a missing drive (a drive that comes back hung must not stop the drain).
Only reads, writes and `fsync` through a descriptor a program already has
open, and its close, are made in place: they hold no lock, and a program
that has the file open waits for its drive. Each
data drive has a pool of up to 8 threads, started as calls come (an idle
thread beyond the first exits after 60 s). A caller queues the call and
waits at most `drive_timeout` seconds (default 30). Before sleeping it polls
for the result for 30 µs, and a thread that finished a call polls for the
next for 100 µs (not with one CPU): without that, the two wake-ups of each
handoff doubled the time of a create. When the limit passes:

- the call fails with `EIO`, and the drive is marked `hung`;
  `state_drive_absent` is true for a hung drive, so it is treated as missing:
  its files are read through parity, nothing on it can be created or
  changed, placement passes it over, and every call into it fails at once
  with `EIO` without being queued;
- a call still in the queue (every thread stuck) is taken off it; one
  running is left to finish (`late`), and its thread frees it;
- `hung` is set under the pool's lock with a late call counted, and cleared
  under it by the thread that finishes the last late call, which logs that
  the drive "answers again" and sets `s->drive_answered`; the journal worker
  takes that as a drive coming back and retries stale positions at once;
- a late call's effect is undone where it can be (`undo_late`): an
  exclusive create is closed and unlinked, any other open closed, a mkdir
  removed, a rename renamed back; anything else (a truncating open, a chmod,
  an unlink) is logged.

`drive_timeout 0` makes the calls in place, as before the pools. The
pools are made in `lr_init` (`dcall_init`) and stopped after the journal in
`main` (`dcall_done`). Parity files are not data drives: their reads and
writes are not made through a pool.

What each excludes:

- **Scrub against drain** (`parity_lock`): a scrub reads data, reads parity
  and possibly rewrites parity for one position; a drain of the same position
  in between would be reported as a mismatch, or overwritten with a block
  computed from older data.
- **Recovery against writes** (`write_lock`): recovery checks that parity is
  current at a position and then decodes with it. A write to another drive's
  file at that position changes the data the decode uses; with the write
  locked out, either it has finished and the position is dirty (recovery
  refuses), or it has not started.
- **Scrub against writes**: a mismatch found while a write is between its
  `pwrite` and its dirty mark is not a parity error. Before counting or
  repairing a mismatch the scrub takes and releases `write_lock` exclusively,
  then asks the journal whether the position is now dirty; if so it is counted
  in `positions_pending` and left to the drain.

Each `lr_file` carries `change_seq`, incremented by every operation that
changes its contents, size, positions or attributes. A live rebuild records
it before reconstructing a file and compares it under `state_lock` (write)
before renaming the result into place.

All three background threads (journal worker, control server, signal scrub)
are created through `lr_thread_create`, which blocks SIGTERM, SIGINT and
SIGHUP in them so that those signals reach the thread running the FUSE loop.

### Checkpoint and crash recovery

Three files describe the array between clean shutdowns: the content file
(the namespace as of the last save), the bitmap file (positions whose parity
was out of date at that save), and the intent log (namespace changes since).

**Checkpoint.** `journal_checkpoint(s)` takes a snapshot under locks and
writes it with none held:

1. Under the content save lock and the journal's `save_lock` (one checkpoint
   and one bitmap write at a time), then `state_lock` for reading (no
   namespace change) and `bitmap_lock` (no change to the dirty set):
   `metadata_build` renders the content file with `generation` incremented;
   `bitmap_snapshot` copies dirty ∪ unsynced batch ∪ stale positions; and
   `intent_mark` appends `gen|N` to the intent log, remembering the offset
   after it.
2. With `state_lock` and `bitmap_lock` released, the bitmap copies are
   written to `<content_path>.bitmap` beside every content path (temp file,
   `fsync`, rename, directory `fsync`), an empty bitmap when there are none;
   at least one copy must be written.
3. `metadata_write` writes the content file to every path.
4. `intent_compact` rewrites the log to hold a header for generation N and
   what follows the marker (temp file, `fsync`, rename). The records after
   the marker are copied without the lock, then whatever was appended
   meanwhile with appends held off for the switch; the directory is synced
   by the next `intent_sync`, before it reports anything durable (until
   then a crash may bring back the old file, which holds everything the new
   one does).

A failure stops the sequence: if the bitmap cannot be written the content
file is not replaced, and if the content file cannot be written the log is
not cut (it then holds the marker, which recovery reads past). Writes on the
mount wait for none of the disk writes. It runs before the filesystem is
first served, every `bitmap_interval` seconds (default 300, down to 1), also
in the middle of a long drain (above), and first thing at unmount.

**Intent log** (`src/intent.c`). Every operation that changes the namespace
appends a record to `<first_content_path>.log` while it still holds
`state_lock` for writing, after the change has succeeded: `file|…`, `dir|…`
and `symlink|…` records exactly as in the content file (add or replace),
`unlink|VPATH`, `rmdir|VPATH`, `rename|FROM|TO` (a file, a symlink, or a
directory with everything below it), and `gone|DRIVE|VPATH` (a directory to
remove from a drive when it is back, as in the content file). A file record is logged when its
positions, size or attributes change: on create, on a write that allocates or
relocates, on truncate, chmod, chown, utimens, on `fsync`, and on release of
a handle that was open for writing. Each line ends in the CRC-32 of the
record. The header names the content-file generation the records follow.

Two more kinds of record are not changes to the namespace:
`dirty|START|COUNT|DRIVE` (parity at those positions may not match the
data, and the blocks of drive `DRIVE` changed; the field is left out when it
is every drive's, and replay takes an unknown name as every drive; see the
journal above) and `gen|N` (the marker a checkpoint appends; records after
it follow content generation N).

The header also carries `# boot: ID`, the kernel's
`/proc/sys/kernel/random/boot_id` when the log was started. Recovery sets
`other_boot` when it is not this boot's (or is missing): the machine went
down, not just the process, and the last unsynced records may be lost. The
mount then makes the block checksums suspect (see
[Block checksums](#block-checksums)).

Appends are not synced one at a time. `lr_fsync` syncs the log after
`fdatasync` on the file, `lr_fsyncdir` syncs the backing directories and the
log, and the worker syncs it every cycle and every `interval_ms` during a
drain. `intent_sync` counts records (`appended`, `synced`): it returns once
every record appended before the call is on disk, syncing (on a duplicate
descriptor, outside the lock) unless a sync that covered them has finished.
A failed append or sync is remembered (`failed`) and makes `fsync` return
`EIO` until a checkpoint whose marker was written after the last failure.

**At mount** (`intent_recover`, after `metadata_load`). No log: the last
shutdown was clean. A log:

1. The records that follow the loaded content file are applied in order:
   those after the header when its generation is the content file's, or
   after the `gen|N` marker whose N is (the content file was saved but the
   log not cut), and everything after that point, across later markers (a
   checkpoint whose content file did not reach the disk). Replay stops at
   the first line that is incomplete or fails its CRC. A log with no such
   point is older than the content file and is not applied. A log whose
   header is newer than every usable content copy is not applied either,
   with a warning.
2. `reconcile_sizes`: each file's recorded size is compared with `lstat` of
   its real file; the real size wins (a file whose real file cannot be seen
   keeps its record). This covers appends that were never logged because the
   block count did not change, and a truncate caught halfway.
3. `state_rebuild_allocators` rebuilds every drive's allocator from the file
   records, so positions are neither leaked nor handed out twice whatever the
   log held; files that grew are given positions.
4. Every position touched by steps 1–3 (old and new ranges of anything
   created, removed, resized or moved), and every position a `dirty` record
   names, is collected in `recover_dirty`, and `main` marks them dirty along
   with the saved bitmap.

Then a checkpoint is taken and a fresh log opened before serving.

**What is not covered.** Log appends reach the kernel at once but the disk
only at the next sync (every few seconds). A daemon that dies leaves them in
the page cache, so they survive; a machine that goes down can lose the last
few seconds of them. A block written in those seconds whose data the
backing filesystem had already written out then has parity out of date with
nothing on disk to say so. The mount after an unclean shutdown suggests a
repair for that case; it does not run one itself.

The bitmap file is binary: `LRBM` magic, `uint32` word count, the array's
32-character ID (as in the content file), `uint64` array, and a CRC-32 of
everything before it, all in host byte order. It is not portable across
machines of different endianness. The file is never removed, so its absence
says something: `journal_set_bitmap_paths` loads the union of the copies
that are there and returns 0; 1 when there is no copy at all; -1 when a copy
has a bad magic, another array's ID (an empty bitmap another array left
would otherwise say nothing here is stale), a word count that does not
match its size, a failed checksum, or a short read. For -1, and for 1 on an array that
holds data, every level is taken out of use and rewritten. Loaded bits at or
above the highest `next_free` of any drive are dropped (`journal_clip`):
nothing is allocated there.

### Instance lock and shutdown

`lr_lock_acquire` (`src/lock.c`) takes `flock(LOCK_EX | LOCK_NB)` on
`<first_content_path>.lock` before the content file is read, in `main` and in
the offline rebuild. The file holds `running PID` or `stopping PID`. If the
lock is held, the caller polls for two seconds (a daemon whose mount has just
gone is about to mark itself stopping); if the holder says `stopping` it
waits for the lock, otherwise it reports the holder and gives up
(`LR_LOCK_BUSY`). The descriptor is inherited across the fork that
`fuse_main` does without `-f`, so the lock is held without a gap; `lr_init`
rewrites the pid.

`main` installs its own SIGTERM/SIGINT/SIGHUP handler (`lr_request_exit`),
because libfuse installs its handlers only where it finds the default
disposition and restores the default before `destroy` runs, which would let
a second signal kill the process in the middle of a save. The handler asks
the session to exit; once shutdown has begun it does nothing. SIGPIPE is
ignored, and the control server sends with `MSG_NOSIGNAL`.

`lr_shutdown` runs from `destroy`, or from `main` if the mount came up and
`destroy` did not run:

1. mark the lock file `stopping`;
2. checkpoint (bitmap, content file, log reset);
3. `ctrl_stop`: sets the stop flag, shuts down the listening socket and the
   connections in progress, joins the threads; a rebuild or scrub in progress
   returns and its client is told `error … the filesystem is unmounting`;
4. `journal_flush`, then `journal_done` (joins the worker and the signal
   scrub thread; the bitmap file saved last is empty if nothing is left
   stale);
5. save the content file again only if step 2 failed or the set of levels in
   use changed during the final drain;
6. `intent_close`: remove the log if a save succeeded, keep it otherwise;
7. close the parity files; `main` then releases the lock.

Steps 2 and 4 are in this order so that everything except the final parity
drain is on disk before anything that can take long. A drive that hangs can
still hold up step 4 indefinitely.

### Scrub and repair

**Scrub** (`SIGUSR1`) verifies parity without modifying anything:

```sh
kill -USR1 $(pgrep -f 'liveraid -c /etc/liveraid.conf')
```

The background worker picks up the request at its next wake-up and hands it
to a thread of its own (`scrub_thread_fn`), so drains, checkpoints and
`fsync` are not held up for the length of the scrub. It walks every parity
position from 0 to `next_free`, reads all data blocks, recomputes parity via
`ec_encode_data`, reads the stored parity of each level in use, and compares
them byte-for-byte. A parity block that lies beyond the end of its file
counts as a mismatch even where the computed block is all zeros. Results are
printed to stderr:

```
scrub: 4096 positions checked, 0 parity mismatches, 0 read errors
```

Each mismatching position is logged first (`report_mismatch`, the first 100
a run), with the levels that differ and the file each drive holds there:

```
scrub: parity level 2 differs at position 1834; data there: d1:/movies/foo.mkv d3:/docs/a.pdf
```

A filesystem mounted in the background has its stderr sent to syslog (see
[Messages](#messages)), so the result line is found there; the control
socket (`scrub`, `scrub repair`) returns it to the caller. `main` blocks
SIGUSR1 and SIGUSR2 first thing, before any thread exists, so every thread
(libfuse's included) inherits that and a daemon still loading is not killed
by one; `liveraid rebuild` ignores both. Once the journal runs, a thread of
its own (`journal_serve_signals`, started by `journal_start`) takes them with
`sigwait` and calls `journal_scrub_request` or `journal_repair_request`,
which wake the worker at once; one sent earlier waits for that thread.
`journal_done` stops the thread first (`pthread_kill` with `signal_stop`
set). A request the worker has not started when the filesystem unmounts is
reported (`journal: the scrub asked for was not run: ...`), not dropped
silently.

**Repair** (`SIGUSR2`) does the same walk but overwrites any mismatched parity
blocks with the correct values, and any parity block it could not read (a
scrub counts that as a read error; writing the block is what makes a bad
sector good again, and until then recovery at that position fails). Such a
block counts as a mismatch, fixed once written:

```sh
kill -USR2 $(pgrep -f 'liveraid -c /etc/liveraid.conf')
```

```
repair: 4096 positions checked, 12 mismatches, 12 fixed, 0 read errors
```

Use repair after the machine went down uncleanly (power, kernel crash), to
fix positions whose log records did not reach the disk. A daemon crash does
not need one: the log names every position that was behind. A new or
replaced parity level does not need one either: it is written by the resync
(see [Parity levels in use](#parity-levels-in-use)). The parity a repair
rewrote is synced before it reports.

**Implementation note:** `parity_scrub` holds `parity_lock` exclusively for
one position at a time, and `state_lock` for reading while it reads the data
blocks. A mismatch is checked against the journal after a `write_lock`
handshake (see [Locks](#locks)): if the position is dirty, being drained or
stale it is counted as pending (`positions_pending`), not as a mismatch, and
left to the drain. Nothing is held between positions, so the drain is delayed
by at most one position's check and writes hardly at all. Only one
scrub or repair runs at a time (`journal_scrub_begin`); a second request gets
`error a scrub is already running` on the socket, or is dropped with a
message when it came by signal. A scrub is abandoned at unmount, and
when `scrub-stop` on the socket sets `s->scrub_cancel` (checked before each
position; cleared when a scrub starts). While one runs, `s->scrub_pos` and
`s->scrub_end` (atomics, 0 when none runs) give `status` its `scrub_pos=`.

Both operations are also available via the control socket while mounted.
The socket path is `<first_content_path>.ctrl`:

```sh
echo "scrub"        | nc -U /var/lib/liveraid/liveraid.content.ctrl
echo "scrub repair" | nc -U /var/lib/liveraid/liveraid.content.ctrl
```

Socket response: `done CHECKED MISMATCHES errors=N` (scrub) or
`done CHECKED MISMATCHES fixed=N errors=N` (repair).

Other socket commands: `rebuild DRIVE [init] [dir=PATH]` and
`rebuild-overwrite …` (what `liveraid rebuild -d DRIVE`, `-i` and `-o`
send; `dir=` carries the drive's directory from the client's config, and
the rebuild is refused when it is not the one the process has: same path but
for trailing slashes, or the same `realpath`), `import [DIR]` (see
[Adoption](#adoption)), which answers `done FILES SYMLINKS skipped=N`, and
`status`, which answers one line of `KEY=VALUE` pairs from `journal_status`,
`parity_valid`, the drive table and the checksums (`levels valid parked
resync dirty stale retry_in absent hung busy scrub scrub_pos parity_full
checksums`; see the README).

One command per connection. Each connection is served on a thread of its
own, up to `LR_CTRL_CONNS` (4) at once; the accept thread answers one more
`error busy: too many connections` and joins the threads that have
finished. One long command runs at a time (`ctrl_claim` takes `busy` under
`conn_lock`): another rebuild, scrub or import is answered `error busy: …
is running`; `status` is always answered. A connection that sends nothing gets no reply and is
dropped after 10 s, and one whose reader stops reading after 30 s. A client
that goes away ends the command it started: a failed reply says so, and so
does `POLLHUP` on its socket, which `ctrl_cancelled` checks before each
file and each block (a socket only shut for writing is not taken as gone).
At unmount `ctrl_stop` shuts the listening socket down, joins the accept
thread and shuts every connection down for reading, so a read waiting for a
command returns. Each command sees `stop` and gives up; its last reply (why
it stopped) is still sent, without waiting once `stop` is set
(`MSG_DONTWAIT`). After at most 2 s the connections whose thread has not
finished (stuck in a send to a client that does not read) are shut down
altogether, and the threads joined.

### Messages

Messages are written to stderr with `fprintf`. In `lr_init`, once libfuse has
forked into the background, `lr_log_to_syslog` (`src/log.c`) checks whether
stderr is `/dev/null`; if so it opens syslog (`LOG_DAEMON`, ident
`liveraid`), makes a pipe, starts a thread that reads lines from it and
passes each to `syslog` (`LOG_ERR` for lines with `ERROR`, `LOG_WARNING` for
`WARNING`/`warning`, `LOG_NOTICE` otherwise), and puts the pipe's write end
on fd 2. The write end is non-blocking: when syslog does not keep up a
message is dropped rather than a filesystem thread blocked. `lr_log_finish`,
at the end of `main`, closes fd 2 and joins the thread, so the last messages
of a shutdown get out.

### Read recovery

`lr_read` loops on `pread` until the request is filled or the file's recorded
size is reached. It turns to parity when the handle has no descriptor (the
drive was missing at open), when `pread` fails with `EIO`, or when `pread`
returns end of file before the recorded size (a real file that has lost its
tail). It never returns a short count before the recorded end: the kernel
would take that as end of file and hand the caller zeros for the rest.

`recover_range` takes `write_lock` exclusively and `state_lock` for reading,
then for each block calls `parity_recover_block`:

1. Ask the journal which levels are out of date at the position. All of them
   (the position is dirty, being drained or stale): fail with
   `LR_RECOVER_STALE`.
2. For the known-failed drive, zero-fill its slot as a placeholder.
3. For every other data drive *d*: read the block at the same parity position.
   If it cannot be read in full, add *d* to the failure list (up to the number
   of usable levels; if more fail, give up).
4. Choose *nfailed* parity levels among those that are in use
   (`parity_valid`), not out of date at this position, and readable in full
   here. Any such subset will do: with a Cauchy matrix every square submatrix
   is invertible.
5. Build an *nd×nd* decode matrix from the rows of the surviving drives and
   the chosen parity levels, invert it with `gf_invert_matrix`, and call
   `ec_encode_data` with the resulting decode coefficients to reconstruct all
   failed blocks simultaneously.
6. Copy the recovered block for the originally-requested drive to the read
   buffer, clamped to the file range.

7. Check every rebuilt block that has a checksum against it (see
   [Block checksums](#block-checksums)); one that does not match was rebuilt
   from a damaged block of another drive, and the call returns
   `LR_RECOVER_BAD`.

If any block cannot be recovered the whole request fails with `EIO`.

A parity block that cannot be read, or that lies beyond the end of its file,
makes that level unusable at that position; it is never taken as zeros.

**Precondition:** parity must be current for the affected positions.
Positions known not to be (dirty, being drained, stale, or loaded from the
bitmap file) are refused. Positions overwritten in place after the last
bitmap save before a crash are not known: run a repair (`kill -USR2`) after
an unclean shutdown before relying on recovery.

### Block checksums

`src/sums.c` keeps a CRC-64 (ISA-L `crc64_ecma_refl`, adjusted never to be
0) of every data block, per drive, in `<first_content_path>.sums.N` (N the
drive's place in the config, from 1). The file starts with a 4096-byte
header (magic, array ID, drive name, block size); the entry for position p
is the 8 bytes at 4096 + 8p, little-endian, and 0 means unknown (never
computed, or no file there). A file that is missing, or whose header names
another array, drive or block size, starts with every entry unknown. A
drive whose file cannot be opened, or a write to which fails, has its
checksums off (the file is removed, so the next mount does not trust it;
if that fails too the checksums become suspect). `sums_sync` (`fdatasync`)
follows `parity_sync` in each drain cycle and resync step, and ends a scrub.
At mount `sums_open` keeps the entries (`LR_SUMS_KEEP`), or empties them
(`LR_SUMS_RESET`) when the out-of-date positions are unknown (no usable
bitmap) or the array is new; an offline rebuild opens them read-only
(`LR_SUMS_READ`).

**The invariant.** An entry and the parity at its position describe the
same bytes: the drain computes both from the same buffers, under
`parity_lock` shared, writing the entries after the parity.

**Touched sets.** The journal keeps, per drive, a sparse set of positions
whose block changed since its checksum was computed (leaves of 32768
positions, allocated on use), plus `touch_all` for changes that are every
drive's (positions loaded from the bitmap file, `LR_ALL_DRIVES`), all
under `bitmap_lock`. The drain takes (clears) a position's touched drives
before it reads the blocks, and puts them back if the update fails. An
allocation failure while recording a touch sets `touch_lost` and makes the
checksums suspect, since a change can then go unrecorded.

**In the drain** (`parity_update_position`). For the touched drives the
checksum is computed and stored. Every other drive's block must still match
its entry; one that does not, with the checksums trusted, changed with no
write recorded: it went bad on its disk. Nothing is written for the
position: the touched set is put back, the update returns
`LR_UPDATE_SUSPECT`, and the position goes on the journal's suspect list.
Before each resync step the worker hands the list to `parity_fix_position`,
which takes `parity_lock` and `write_lock` exclusively and checks again. It
decodes the touched and bad drives together from the levels in use (parity
still describes all of them as they were), and accepts the result only if
every block it decoded that has a checksum matches it and any spare level
agrees. It writes each restored block back in place (`write_block_at`: an
open through the drive's call pool, `pwrite` and `fdatasync` on that
descriptor, under `state_lock` shared, after checking that the block there
still has the bad checksum) and asks the kernel to drop its cached pages of
the file (`s->on_restore`, `fuse_invalidate_path`). Then the position is
drained again. If parity cannot restore the block (one level, and another
drive's block there touched), the error names the file, the bad drive is
put back as touched, and the drain takes the block as it reads.

**Suspect checksums** (`s->sums_suspect`, saved as `# checksums: suspect` in
the content file). After the machine went down (the intent log is another
boot's), on a lost touch, or when a checksum file could not be removed
after a failed write, a mismatch is taken as a change: the drain and the
scrub recompute the entry and restore nothing. A repair clears it when it
has checked every position without a read error, the journal has been
flushed, and no position is stale.

**In a scrub** (`parity_scrub`). Each block that has an entry is checked
against it; one with none gets one where parity agrees. A position with a
bad block counts as a mismatch, and its bad blocks as `blocks_damaged`:

- parity agrees with the data: the damage is in parity too (or the checksum
  is wrong); a repair takes the checksum from the data;
- parity does not agree: `restore_from_parity` decodes the bad blocks from
  the levels that are readable here and checks them as above; a repair
  writes them back (`blocks_restored`) and then rewrites any level that
  still differs;
- parity cannot restore them: as without checksums, a repair makes parity
  agree with the data.

Positions waiting in the journal are counted as pending first, as for a
parity mismatch.

**In recovery.** `parity_recover_block` returns `LR_RECOVER_BAD` for a
rebuilt block that does not match its entry: reads fail with `EIO`, a
rebuild fails the file (`fail VPATH checksum mismatch at block N` on the
socket).

`status` reports `checksums=on|suspect|partial|off` (`sums_state_word`).

### Drive identity

`src/drive.c`. The array ID (32 hex digits from `/dev/urandom`) is generated
at the first mount and stored as `# array_id:` in the content file. Each data
drive's root holds `.liveraid-drive`:

```
liveraid drive
array: 0123456789abcdef0123456789abcdef
name: d1
```

written through a temp file, `fsync`, rename and directory `fsync`.
`drive_check_all` runs at mount after the content file and intent log are
loaded, and in an offline rebuild. For each drive it sets `lr_drive.absent`
(read and written with `__atomic`; `state_drive_absent`) when the directory
is missing, the marker cannot be read, or there is no marker but the drive
has file records; writes the marker for a drive with no marker and no files;
and fails (refusing the mount) on another drive's marker, another array's, or
a file that is not a marker.

An absent drive is never touched: `state_pick_drive` skips it (and
`drive_usable` marks a drive absent the moment its marker is gone, checked
with one `lstat` per drive per placement); `lr_open` does not open its real
files (a read-only open goes to parity, any other fails with `EROFS`);
unlink, rename, truncate, chmod, chown and utimens of its files, and the
rename of a directory holding any, fail with `EROFS`;
`lr_getattr` reports the stored attributes; its blocks cannot be read
(`block_src_find` marks them absent), so parity treats them as missing; `readdir` and the directory branches
of `lr_getattr` skip it; and `mkdirs_p` never creates a drive root. Every
`LR_STALE_RETRY_S` (60 s) the worker calls `drive_recheck_absent`, which
takes back each absent drive whose marker is right again, and retries the
stale positions at once if any came back. A live rebuild does the same when
it ends.

`drive_prepare_rebuild` runs before a rebuild writes: marker OK goes ahead;
another marker, or an unreadable one, is refused; no marker requires the
directory to exist and to be a mount root (`st_dev` differs from its parent's)
unless `-i` / `init` was given, and the marker is then written. Rebuilt files
go through `drive_open_temp` (`mkostemp` of `.lr-rebuild.XXXXXX` in the
target directory) and directories through `drive_mkdirs`, which never creates
the drive root and gives each directory it makes the mode and owner of its
record. `drive_restore_dirs` then makes every directory record that has no
backing directory on any present drive (its only copy was on the drive being
rebuilt), with its recorded mtime.

**Reserved names.** `drive_compute_reserved` (at mount, after the markers)
turns each content path with its `.tmp`, `.bitmap`, `.bitmap.tmp`, `.ctrl`,
`.lock` and `.log` siblings, the first content path's `.sums.N` (one per
drive), and each parity path, into a virtual path when
it lies inside a data directory (comparing `realpath` of the parent
directories), and adds `/.liveraid-drive` and `/.liveraid-drive.tmp`.
`drive_is_reserved` is checked by create, mkdir, symlink and the rename
target (`EPERM`), and by adoption.

### Adoption

`src/import.c`. `import_untracked(s, mask, subtree, live, &result)` walks
the subtree on each drive in `mask` that is present, staying on the drive's
filesystem (`st_dev`). For every regular file whose path is free
(`import_path_free`: no file, symlink or directory record at it and no file
or symlink record above it) `import_adopt_file` builds a record from
`lstat`, allocates `blocks_for_size` positions on that drive, marks them
dirty, adds the owner read and write bits to the real file if it lacks
them, and logs it. A real symlink becomes a symlink record and is unlinked.
Reserved names, `.fuse_hidden*`, other file types and names taken by a file
on another drive are skipped (counted, and logged for a conflict).
`.lr-rebuild.*` files are removed when `live` is 0 (at mount nothing can be
writing them) and left alone otherwise. With `live` set each adoption takes
`state_lock` for writing and re-checks the entry under it.

Callers: `main` before the first checkpoint, on every drive after an
unclean shutdown and on drives `drive_check_all` has just initialised;
`lr_create`, whose exclusive `open` of the real file failing with `EEXIST`
means a stray, adopted on the spot and then opened as an existing file
(`EEXIST` for an `O_EXCL` caller); `lr_rmdir`, when a backing directory of a
directory with no records under it is not empty (the subtree is adopted and
`ENOTEMPTY` returned); and the `import` control command.

**Parity file header.** Block `pos` of a level is at `LR_PARITY_HDR` (4096)
`+ pos × block_size`. The header is text padded with zero bytes:

```
liveraid parity
version: 1
array: 0123456789abcdef0123456789abcdef
level: 1
blocksize: 262144
```

`parity_open` writes it into an empty file (or one holding nothing past a
header), and otherwise refuses with `LR_PARITY_REFUSE` on another version,
array, level or block size, or a file without the magic line. It also
refuses two levels that are one file (`st_dev`/`st_ino`), and takes
`flock(LOCK_EX | LOCK_NB)` on each file for the life of the handle, so a
second array naming the same file is refused. Group and other access is
removed (`fchmod`). `parity_level_size` reports the size less the header.

### Drive failure handling

When a drive is physically missing or returns errors, LiveRAID degrades
gracefully at the file level:

**Read-only access (transparent):** If `open(2)` on the real file fails with
an error that means it is out of reach (`backing_unavailable`: `ENOENT`,
`EIO`, `ENXIO`, `ENOTCONN`, `ENODEV`, `ESTALE`, `ENOMEDIUM`), and the file
was opened `O_RDONLY`, and parity is configured, `lr_open` allocates an `lr_fh_t` with `fd = -1` and stores its
pointer in `fi->fh`, then returns success. Subsequent `read` calls detect
`fh->fd == -1` and go straight to the parity recovery path described above.
No error is ever returned to the calling application; it reads the file as if
the drive were healthy.

**Metadata (mode/uid/gid/mtime):** When the real file is not accessible,
`lr_getattr` returns the stored mode, uid, gid, and mtime from the content
file. These values are populated at `create` time via `fstat` and updated when
`chmod`, `chown`, or `utimens` is called on the virtual path.

**Changes elsewhere while a drive is missing:** parity at the positions the
missing drive's files occupy cannot be recomputed. A write, truncate or
unlink on another drive at such a position leaves it stale (see
[Stale positions](#stale-positions)): the missing drive's block there is
lost, since the old parity describes data that has been overwritten, and the
new data is unprotected until the drive is back and the position is retried.
Positions nobody changes stay recoverable.

**Write access:** On a drive that is absent (see [Drive identity](#drive-identity))
opening a file for writing, `truncate`, `chmod`, `chown`, `utimens`, `unlink`
and `rename` fail with `EROFS`, as does renaming a directory that holds a
file on it: the real file is out of reach, and a record dropped or renamed
now would disagree with it when the drive returns. On a drive that is present
but has lost a real file, writes fail with the underlying error (`ENOENT`)
and `unlink` drops the record. `unlink` removes the real file first, under
`state_lock`; if that fails (other than `ENOENT`) the error is returned and
the record stays.

A read-only handle opened while its real file could not be opened (`fd` -1)
tries to open it again at each read and keeps the descriptor once it can
(`__atomic` compare-and-swap on `fh->fd`), so a file that has been rebuilt
or whose drive has returned is read directly rather than decoded.

**Directory rename:** `lr_rename` on a directory renames the backing
directory on every drive that has one, creating the destination's parents
where needed and undoing the drives already done if one fails, then re-keys
every file, directory record and symlink at or below the old path
(`state_rename_tree`). The destination may be an empty directory (it is
replaced, as `rename(2)` does); a non-empty one gives `ENOTEMPTY`, a file or
symlink `ENOTDIR`, a path inside the source `EINVAL`. A drive that is missing
at the time is not renamed: its files keep their old real paths.

**File rename:** only `RENAME_NOREPLACE` is accepted (an exchange cannot be
made across drives, a whiteout not at all). A file renamed over a file on
another drive cannot replace it in one `rename(2)`: `set_aside` first
renames the old real file to `<real>.lr-replaced-N` on its drive (if that
fails nothing has changed), the source is renamed into place, and the old
file is then unlinked, or put back if the rename failed. Errors from making
backing directories (`make_backing_dir`, `mkdirs_p`) are returned as they
are, so a full or read-only drive gives `ENOSPC` or `EROFS`, not `ENOENT`.
Names longer than `NAME_MAX` are refused for symlinks and renames too,
which have no real file to make the backing filesystem refuse them.

**Unlink while open:** libfuse does not pass on the unlink of an open file,
or a rename over one: it renames the file to `.fuse_hidden%08x%08x` and
unlinks that name after the last close. `lr_rename` takes a rename to such
a name (`is_fuse_hidden`) as the unlink it stands for: the real file is
unlinked and the record dropped (`file_drop`); `file_retire` keeps the
record, marked `unlinked`, until the last handle is released. Reads,
writes, `fsync` and `ftruncate` go through the handle's descriptor and
touch no parity. `lr_unlink` of a hidden name that has no record succeeds
(libfuse's cleanup), and create, mkdir and symlink refuse such names, so
no record ever has one. A crash leaves nothing behind, and the directory
can be removed while the file is open; libfuse then passes the handle's
calls a NULL path, which `lr_getattr`, `lr_truncate` and `lr_fsyncdir`
allow for. `fchmod`, `fchown` and `futimens` reach liveraid by name only
(the kernel sends no handle with them), so on such a file they fail.

**Replace by rename while others open the name:** libfuse holds the path of
each request, and every directory above it, against renames and unlinks
until the request is answered (its tree lock), so `lr_open` can open the
real path after letting go of `state_lock` and still get the file its
record names. An open whose node has just been renamed over or hidden finds
no record (or libfuse finds the node has no name) and returns `ESTALE`,
which makes the kernel look the name up again and retry once. When a second
rename lands between that lookup and the retried open, the caller gets
`ESTALE`: about one open in 100,000 under a loop that renames over the name
as fast as it can (integration test 58), never on a local filesystem. Only
the low-level FUSE API, with inode-based requests and the replaced file kept
reachable until the kernel forgets its node, would close that gap.
`lr_getattr` answers for the handle when it has one, so `fstat` on a file
whose name was renamed over does not fail.

**Directory listings and `statfs`:** `lr_readdir` lists records from the
directory index and real entries from each drive that is present (each
backing directory read whole in the drive's pool, `dc_list_dir`); a
backing directory that cannot be read (other than `ENOENT` or `ENOTDIR`,
or a drive that hangs) is logged with its drive, and the listing goes on
with the others. `lr_statfs` adds up the block and inode counts of the drives that
are present, counting each filesystem once (by `st_dev`), and reports
`NAME_MAX` as the longest name.

**Extended attributes:** Xattrs are stored on the underlying drive filesystem
and are not recorded in the content file. `rebuild` reconstructs file data and
metadata (mode, uid, gid, mtime) but not xattrs; use `rsync --xattrs` or
equivalent after rebuild to restore them. Until then `getxattr` on a file whose
drive is missing returns `ENODATA` and `listxattr` returns an empty list, so
tools that copy attributes still work on a degraded array.

A directory can have a backing directory on several drives. Its attributes are
the union over them: `getxattr` returns the first drive's value that exists,
`listxattr` merges the names, and `setxattr`/`removexattr` apply to every
backing directory under the write lock (`XATTR_CREATE`/`XATTR_REPLACE` are
checked against the union first). A backing directory whose filesystem has
no xattr support (`ENOTSUP`) counts as holding none: reads use the others,
a change succeeds if one backing directory took it, and `ENOTSUP` is
returned only when all of them refuse. When a file create, rename or `mkdir` makes
a directory on another drive, `make_backing_dir` copies the mode and the
attributes from an existing backing directory. A failed `setxattr` stops at
the drive that refused, so earlier drives may already hold the new value.

Symlinks exist only in the content file: reads report no attributes, and
writes fail with `EPERM` for `user.*` (as on any Linux filesystem) and
`EOPNOTSUPP` otherwise.

**setuid/setgid and file capabilities:** once `getxattr` is implemented the
kernel asks for `security.capability` before every write, one extra round trip
per write. `lr_init` therefore enables `FUSE_CAP_HANDLE_KILLPRIV_V2`, after
which the kernel asks once per file and the filesystem clears privileges
itself: `drop_suid_sgid` runs on write, truncate and open with `O_TRUNC`,
clearing setuid (and setgid on group-executable files) on the real file and in
the stored mode unless both the caller and liveraid are root. `chown` re-reads
the mode, since the underlying filesystem clears the bits there.
`security.capability` is dropped by the underlying filesystem whenever the
real file is written or truncated. On a kernel or libfuse without the
capability the per-write lookup remains and the kernel clears the bits.

### Metadata

The content file is written to every configured `content` path by each
checkpoint (see [Checkpoint and crash recovery](#checkpoint-and-crash-recovery)):

```
# liveraid content
# version: 2
# generation: 42
# array_id: 0123456789abcdef0123456789abcdef
# blocksize: 262144
# parity_levels: 2
# parity_valid: 1 2
# drive_next_free: 1 2792
# drive_next_free: 2 4
# next_ino: 7
file|1|/movies/foo.mkv|734003200|0|2792|1706745600|0|100644|1000|1000|3
file|2|/docs/a.pdf|1048576|0|4|1706745601|0|100600|1000|1000|5
dir|/movies|40755|1000|1000|1706745600|0|2
dir|/docs|40700|1000|1000|1706745601|0|4
symlink|/docs/latest|/docs/a.pdf|1706745602|0|1000|1000|6
gone|2|/old/photos
# crc32: A3F1CC02
```

Header lines (before `file|`, `dir|`, and `symlink|` records):

- `# version: N` — format version. A file with a higher version than this
  build writes is refused.
- `# generation: N` — incremented by every save. Among several copies the
  highest generation that passes its checksum is the one loaded, and the
  intent log names the generation its records follow.
- `# array_id: HEX` — the array's ID (see [Drive identity](#drive-identity)).
- `# blocksize: BYTES` — must equal the configured block size; a mismatch
  refuses the mount (every position would mean a different byte range).
- `# parity_levels: N`, `# parity_valid: L …` — see
  [Parity levels in use](#parity-levels-in-use).
- `# drive_next_free: NAME N` — high-water mark of the position allocator for
  drive `NAME`; one line per drive, in config order. The order is compared
  with the config at load (a drive whose mark is above 0 has held data). A
  value that is not a plain number below 2³² is skipped. The free positions
  are not saved: the load works them out from the records.
- `# next_ino: N` — the inode number the next new record gets (see
  **Inode numbers** below).
- `# checksums: suspect` — present while the block checksums are suspect
  (see [Block checksums](#block-checksums)).

File fields: `file|DRIVE|VPATH|SIZE|PARITY_POS_START|BLOCK_COUNT|MTIME_SEC|MTIME_NSEC|MODE|UID|GID|INO`

Directory fields: `dir|VPATH|MODE|UID|GID|MTIME_SEC|MTIME_NSEC|INO`

Symlink fields: `symlink|VPATH|TARGET|MTIME_SEC|MTIME_NSEC|UID|GID|INO`

Directories to remove from a drive when it is back: `gone|DRIVE|VPATH` (see
**Directories removed while a drive is missing** below).

- `VPATH` and `TARGET` are escaped so a name can never be mistaken for a field
  or record delimiter: backslash is written as `\\`, `|` as `\p`, and newline
  as `\n`.
- `MODE` is the full `st_mode` value in octal (e.g. `100644` = regular file, `40755` = directory).
- `UID` / `GID` are decimal owner and group IDs.
- Directory records are written for directories that have been explicitly created
  (`mkdir`) or had a metadata operation applied (`chmod`, `chown`, `utimens`).
  `getattr` answers from the record: mode, owner and the stored mtime, which
  `utimens` sets and which moves to the current time when an entry is
  created, removed or renamed in the directory (`touch_parent`; not logged);
  atime and ctime equal it. A record makes the directory exist on its own
  (`is_any_dir`, `readdir`), even with no backing directory on any present
  drive, and so does a symlink or directory record below it. A directory
  without a record reports the `lstat` of the first backing directory found
  on a drive that is not missing, or mode `0755`, the daemon's uid/gid and
  zero times when there is none (the kernel checks access against this:
  `default_permissions`).
- Symlink records carry no drive or parity fields; `getattr` always reports
  `S_IFLNK | 0777` with `st_size` equal to `strlen(target)`.
- `INO` is the record's inode number. One that is missing, is not a number,
  is 0 or 1, or is 2⁶² or more is replaced by a new one at load.
- Import gives every directory it adopts a record (with the mode, owner and
  mtime it has on the drive), the directory it starts from and those above
  it included; so does a rename of a directory that has none.

**Inode numbers** (`LR_INO_ROOT` in `state.h`). `lr_init` sets libfuse's
`use_ino`, so `st_ino` and `d_ino` are what `getattr` and `readdir` give
rather than libfuse's node IDs, which are handed out in lookup order and
change at every mount. Every record has a number of its own (`ino`): it is
given the next one from `next_ino` when it is first inserted
(`state_insert_*`), keeps it through renames (`state_rename_tree` and the
file rename re-key the record), and is saved with it, in the content file
and in the intent log's records, so a record made since the last save has
the same number after a crash. Numbers are not handed out again while the
array lives (a crash can lose the last ones handed out to records that were
removed before the log reached the disk). The root is 1. `state_check_inos`
runs after the load and after the replay: a record whose number another
record already has (all but the first in list order) gets a new one, and
`next_ino` is set past every number held. A directory without a record
(only a drive has it, or only records below it say it exists) gets
`state_implicit_ino(path)`: a 64-bit hash of the path with bit 62 set, a
range no record number reaches; it changes if the directory is renamed or
gets a record. `getattr` with a handle answers with the record's number
(`stat_with_record`, `stat_from_record`); `readdir` hands every entry to the
kernel with its number and type, with full attributes in readdir-plus where
the record gives them.

**Directories removed while a drive is missing** (`lr_gone` in `state.h`,
`drive_sweep_gone` in `drive.c`). A backing directory on a drive that is
missing or hung cannot be removed when the directory is: `lr_rmdir`, and a
directory rename for its old path, add an entry (path, drive) for every
such drive (`dir_gone_from_absent`), logged as a `gone|DRIVE|VPATH` record
and saved in the content file. When the drive is back, what is left of the
directory there is removed, deepest first, so it does not come back with
the drive: the sweep runs at the end of `drive_check_all` (at mount, before
any import, and in the offline rebuild), when `drive_recheck_absent` finds a
drive back, and when a hung drive answers again (journal worker). A tree
that holds anything but directories (a file the array does not know of) is
left where it is, with a message. An entry is dropped as soon as the path is
wanted again: a directory record made at or below it, a file or symlink
record below it, or a directory renamed to it (`gone_wanted`, in the insert
functions, `state_move_symlink` and `state_rename_tree`), so intent replay
drops it too. The sweep checks the records again before removing anything.

**Directory index** (`state.c`). Whether a name is a directory, and what a
directory holds, come from the records, not from walking them: for every
directory that has records (file, symlink or directory) strictly below it,
`dnode_table` holds an `lr_dnode` with the count (`below`) and a hash of
its children's names, each with the number of records at or below it.
`state_insert_*`, `state_remove_*`, `state_unlink_file`,
`state_move_symlink` and `state_rename_tree` keep it, one hash step per
path component. `state_dir_below` answers `dir_has_entries` (and so
`is_any_dir`, rmdir's emptiness check and rename onto a directory), and
`state_dir_children` gives `readdir` its names. A directory with no records
below it is still found through its backing directories (`lstat` per drive
that is present). If memory runs out keeping the index it is emptied
(`dindex_bad`) and those callers walk the record lists, as all of them did
before.

**Record paths.** A record's vpath, a file's real path and a symlink's
target are heap strings at their own length (`lr_file_new`,
`lr_file_set_path`, `lr_dir_new`, `lr_symlink_new` and the matching
`_free`), so a file record is 128 bytes and its two paths (it was 8.3 KiB).
A rename frees the strings it replaces, so they are read only under
`state_lock` (intent replay at startup and the offline rebuild run alone).
Renames allocate before they change anything: `state_rename_tree` makes
every new path first and returns -1, having changed nothing, when memory
runs out (the directory branch of rename then moves the backing directories
back, as for a drive that refuses), and the file and symlink branches make
their new strings before they unlink anything.

**readdir** gathers the names under `state_lock` for reading, with what the
records say about each (readdir-plus), then releases it before it `lstat`s
the real files and hands the names to the kernel; a hash set of the names
gathered keeps each name to one entry. Directories that only exist on a
drive (no record at or below them) are added from a listing of each
present drive's backing directory (`dc_list_dir`).
- A record with missing fields is skipped on load. A file record that names a
  drive the config does not have refuses the mount: dropping it would free
  its positions and, at the next save, erase it. So does one whose path in
  its drive's directory would not fit in `PATH_MAX` (`LR_REC_REAL`; the
  drive was moved to a longer directory): a path cut short names another
  file. Replay of such an intent-log record is skipped with a warning.

Paths are checked for length where they are made. Create, mkdir, symlink and
rename refuse (`ENAMETOOLONG`) a name whose path would not fit in `PATH_MAX`
on some drive, a directory rename checking the longest path below it.
`real_path_on_drive` turns a path that would be cut short into an empty
string, which names nothing (`ENOENT`), as a drive without the entry.

The `# crc32:` footer is the IEEE 802.3 CRC32 of everything before that line.

**Load** (`metadata_load`). Every configured path is read in full and checked:
the first line must be `# liveraid content`, and the footer must be present
and match. The valid copy with the highest
generation is parsed (from memory, so a file cannot change underneath it).
The outcomes are:

- no file exists at any path: a new array (`content_loaded = 0`);
- at least one valid copy: loaded; the copies that were missing, damaged or
  older are replaced by the save that precedes serving;
- files exist but none is valid (truncated, corrupt, unreadable): the mount
  is refused, and nothing is written.

**Save** (`metadata_save`). The file is built in memory, then for each path
written to `PATH.tmp`, synced, renamed over `PATH`, and the directory synced;
every step is checked and a failed temp file is removed. It returns 0 when
every path was written, 1 when some were (reported, and retried by the next
save), and -1 when none were. Saves are serialized by a mutex and run under
`state_lock` held for reading.

## Source Layout

```
liveraid/
├── Makefile
├── liveraid.conf.example
├── tests/
│   ├── test_harness.h  # Minimal ASSERT / RUN / REPORT macros
│   ├── test_alloc.c    # lr_pos_allocator: alloc, free, merging, extent reuse
│   ├── test_hash.c     # lr_hash: insert/find/remove, growth, chain removal
│   ├── test_list.c     # lr_list: insert/remove (head, tail, middle, sole)
│   ├── test_state.c    # lr_state: file/dir CRUD, pos-index, drive selection
│   ├── test_metadata.c # metadata_load/save: roundtrip, short records, allocator state,
│   │                   # name escaping, long records; damaged and stale copies,
│   │                   # failed saves, blocksize/drive checks, parity-level headers
│   ├── test_config.c   # config_load: valid configs, error paths, defaults;
│   │                   # absolute paths, drive names, repeats and collisions
│   ├── test_journal.c  # journal worker: flush drains; requests are not lost while busy;
│   │                   # drain chunk split; journal whose worker never started;
│   │                   # bitmap file load/save, checksum, copies, clipping;
│   │                   # one scrub at a time
│   ├── test_parity.c   # encoding matrix; update/recover on real files; unreadable
│   │                   # blocks; added drive; stale positions; per-level failure,
│   │                   # parking and resync; level checks at open; parity file
│   │                   # header, lock and mode; scrub scope; block checksums:
│   │                   # store, touched sets, damage found by the drain and the
│   │                   # scrub, checked recovery, suspect mode
│   ├── test_lock.c     # instance lock: exclusive; waits for a stopping holder;
│   │                   # grace period for a holder that is exiting
│   ├── test_intent.c   # intent log: replay, torn tail, generation mismatch,
│   │                   # size reconciliation, allocator rebuild; dirty
│   │                   # records with their drive; log of another boot
│   ├── test_dcall.c    # drive call pools: results and errno, timeout and
│   │                   # hung drive, late open closed, no-limit mode
│   └── integration.sh  # live FUSE tests (see AGENTS.md)
└── src/
    ├── main.c          # Entry point: arg parse (help, mountpoint, FUSE defaults),
    │                   # mountpoint checks, umask/rlimit, rebuild dispatch,
    │                   # instance lock, load + intent recovery + drive markers +
    │                   # parity level check + first checkpoint, signal
    │                   # handlers, fuse_main (threads are started later, by
    │                   # lr_init in fuse_ops.c)
    ├── drive.h/c       # Array ID, drive markers, missing (absent) drives,
    │                   # rebuild target checks and temp files, directory
    │                   # restore, reserved names
    ├── dcall.h/c       # Per-drive call pools (dc_*): calls made under
    │                   # state_lock, data block reads, getattr, listings,
    │                   # statfs, limited by drive_timeout; hung drives and
    │                   # undo of late calls
    ├── import.h/c      # Adoption of files and symlinks on the drives that the
    │                   # content file does not know
    ├── lock.h/c        # Instance lock on <content>.lock (flock; running/stopping)
    ├── intent.h/c      # Intent log <content>.log: append, sync, reset, recovery
    ├── sums.h/c        # Block checksums <content>.sums.N: open, get, put, sync
    ├── config.h/c      # INI-style config parser
    ├── state.h/c       # In-memory state, file table (lr_hash),
    │                   # file list (lr_list), dir table/list,
    │                   # symlink table/list, directory index (dnode_table:
    │                   # records below each directory, its children),
    │                   # drive selection, per-drive position index
    │                   # lr_file: vpath, real_path, size, parity positions,
    │                   # mtime, mode, uid, gid, change_seq
    │                   # state_rename_tree, state_rebuild_allocators,
    │                   # lr_thread_create; state_lock / write_lock / parity_lock
    │                   # lr_dir: vpath, mode, uid, gid, mtime
    │                   # lr_symlink: vpath, target, mtime, uid, gid
    ├── lr_hash.h/c     # Intrusive separate-chaining hash map (FNV-1a)
    ├── lr_list.h/c     # Intrusive doubly-linked list
    ├── alloc.h/c       # Per-drive parity-position allocator (sorted free extents + high-water mark)
    ├── metadata.h/c    # Content-file load/save (atomic write, CRC32, generation;
    │                   # newest valid copy wins); 12-field file records with
    │                   # mode/uid/gid; escaped names; record helpers shared
    │                   # with the intent log
    ├── fuse_ops.h/c    # FUSE3 high-level operation callbacks
    │                   # lr_fh_t per-open struct (fd + lr_file pointer) in fi->fh;
    │                   # the pointer follows the file across renames, and a record
    │                   # unlinked while open is freed on the last release
    │                   # lr_do_symlink / lr_readlink: symlink support
    │                   # lr_getxattr / lr_listxattr / lr_setxattr / lr_removexattr:
    │                   # delegated to the real file; directories use every
    │                   # backing directory (dir_*xattr, make_backing_dir)
    │                   # lr_init: FUSE_CAP_HANDLE_KILLPRIV_V2; drop_suid_sgid
    │                   # lr_read/recover_range, lr_fsync/lr_fsyncdir,
    │                   # lr_request_exit/lr_shutdown
    ├── parity.h/c      # Parity file I/O, ISA-L encode/recover wrappers,
    │                   # lr_alloc_vector, parity_open/parity_check_levels,
    │                   # parity_update_position, parity_recover_block
    │                   # (multi-drive, any usable levels), parity_scrub
    ├── journal.h/c     # Dirty-position bitmap + background worker thread
    │                   # (parity drain and sync, checkpoint, flush by batch
    │                   # sequence, stale and per-level stale positions with
    │                   # retry backoff, resync of levels not in use, scrub
    │                   # thread, status)
    ├── log.h/c         # stderr to syslog for a background mount
    ├── rebuild.h/c     # Drive rebuild from parity
    │                   # (try_live_rebuild via ctrl socket; offline fallback
    │                   # under the instance lock; -o to replace present files;
    │                   # -i to write into an unmarked plain directory)
    └── ctrl.h/c        # Unix domain socket control server
                        # (a thread per connection, one long command at a
                        # time; live rebuild with re-check before rename and
                        # drive-directory check, scrub, repair, import,
                        # status; timeouts; cancels on hang-up and unmount)
```

Runtime dependencies: `libfuse3`, `libisal`. No external source trees required.
