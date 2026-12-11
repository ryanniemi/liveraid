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

The file is stored entirely on that drive. Its real path is
`<drive_dir>/<virtual_path>`.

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

A position index per drive (`state_rebuild_pos_index`, binary search in
`state_find_file_at_pos`) maps a position to the file occupying it. Files
with no blocks are left out: a truncated file keeps the start position it last
had, which may now lie inside another file's range.

Each drive has its own sorted free-extent allocator. Positions are allocated
first-fit from free extents, falling back to the per-drive `next_free`
high-water mark. Freed ranges are merged with neighbors and persisted in the
content file as `# drive_next_free:` and `# drive_free_extent:` header lines.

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
| `write` / `truncate` growth that relocates the file | All blocks at the old positions (so parity there no longer includes the file) and all blocks at the new positions |
| `truncate` (shrink) | Freed blocks (so they are zeroed in parity), and the new last block when the cut falls inside it (the bytes after the cut are now zeros) |
| `open` or `create` with `O_TRUNC` on an existing file | All blocks the file occupied (the open empties the real file, so they are freed) |
| `unlink` | All blocks the deleted file occupied |

A write holds `write_lock` shared from before its `pwrite` until its
positions are marked dirty, so nothing that takes `write_lock` exclusively (a
recovery, a scrub's check of a mismatch) can see data that has changed without
also seeing the dirty mark (see [Locks](#locks)).

Dirty positions are recorded in a per-bit bitmap (one bit per position).
A background worker thread wakes on a timer (default every 5 seconds, or
sooner if `bitmap_interval` is shorter). On each wake-up it:

1. runs the checkpoint if the save interval has elapsed (see
   [Checkpoint and crash recovery](#checkpoint-and-crash-recovery));
2. syncs the intent log (`intent_sync`);
3. atomically swaps out the current bitmap, replaces it with an empty one,
   and drains the old one;
4. writes a few positions of any parity level that is being rewritten in
   full (`resync_step`, see [Parity levels in use](#parity-levels-in-use)),
   and goes round again without sleeping while that has more to do.

`journal_mark_dirty_range` does not signal the
worker; drain is timer-driven so that dirty positions are still in the bitmap
when the periodic save fires. Explicit flushes — `fsync` (`lr_fsync` →
`journal_flush`) and unmount — wake the worker directly and block until the
bitmap is empty. Closing a file does not flush: `lr_flush` is a no-op, so
parity for a just-closed file becomes current at the next timer drain.
A flush, scrub, repair or stop request made while the worker is busy sets
`wake_pending`, which the worker checks before sleeping, so the request is
handled at once instead of after the next timeout.

If `parity_threads` is 1 (default), dirty positions are processed serially.
If `parity_threads` is greater than 1, the dirty positions are collected into
an array and divided into contiguous chunks whose sizes differ by at most one
(`journal_chunk`; never more chunks than positions); each chunk is handled by
a separate thread, each with its own scratch vector. For each position
`drain_position` takes `parity_lock` shared and `state_lock` for reading, and
calls `parity_update_position`. If there is no memory for the scratch blocks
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
parity file that is open, whether or not the level is currently in use. The
caller must hold `state_lock` for reading. It returns -1 only when the data
could not be read (nothing is written then); parity files whose write failed
are reported per level through `failed_levels`.

On unmount `journal_flush` kicks the worker and blocks until both the bitmap
is empty **and** the worker has finished writing the batch it is currently
processing. Parity is therefore consistent with the data at rest after a
clean unmount, except at positions the drain could not update (below).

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
- Stale positions are retried every 60 s (`LR_STALE_RETRY_S`), and at once
  when a live rebuild finishes (`journal_retry_stale`).
- They are saved with the dirty bitmap, including at unmount, and loaded as
  dirty positions by the next mount.
- `journal_stale_levels(pos)` returns `JOURNAL_ALL_LEVELS` for a position
  that is dirty, in the batch being drained, or stale; `journal_position_stale`
  is the yes/no form. `parity_recover_block` returns `LR_RECOVER_STALE` for
  such a position instead of decoding with parity that no longer matches the
  surviving data.
- The count is logged when it changes (`journal: parity is stale at N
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
`parity_lock` shared and `state_lock` for reading), which writes all levels.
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

Order: `parity_lock` → `write_lock` → `state_lock`. `parity_lock` and
`write_lock` are created with writer preference
(`PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP`), since their exclusive
holders are rare and their shared holders constant; neither is ever taken
recursively.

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

**Checkpoint.** `journal_checkpoint`, holding `state_lock` for reading so
that no namespace change falls between the steps:

1. `journal_bitmap_save` writes dirty ∪ in-flight ∪ stale positions to
   `<first_content_path>.bitmap` (temp file, `fsync`, rename), or removes the
   file when there are none;
2. `metadata_save` writes the content file to every path, with
   `generation` incremented;
3. `intent_reset` cuts the log back to a header carrying the new generation.

A failure stops the sequence: if the bitmap cannot be written the content
file is not replaced, and if the content file cannot be written the log is
not cut. It runs before the filesystem is first served, every
`bitmap_interval` seconds (default 300, down to 1; the worker wakes at
`min(5 s, bitmap_interval)`), and first thing at unmount. The periodic one
runs at the start of a worker cycle, before the swap, so the saved bitmap
holds the positions about to be drained; a drain longer than the interval
delays the next one.

**Intent log** (`src/intent.c`). Every operation that changes the namespace
appends a record to `<first_content_path>.log` while it still holds
`state_lock` for writing, after the change has succeeded: `file|…`, `dir|…`
and `symlink|…` records exactly as in the content file (add or replace),
`unlink|VPATH`, `rmdir|VPATH`, and `rename|FROM|TO` (a file, a symlink, or a
directory with everything below it). A file record is logged when its
positions, size or attributes change: on create, on a write that allocates or
relocates, on truncate, chmod, chown, utimens, on `fsync`, and on release of
a handle that was open for writing. Each line ends in the CRC-32 of the
record. The header names the content-file generation the records follow.

Appends are not synced one at a time. `lr_fsync` syncs the log after
`fdatasync` on the file, `lr_fsyncdir` syncs the backing directories and the
log, and the worker syncs it every cycle. A failed append or sync is
remembered (`failed`) and makes `fsync` return `EIO` until the next
checkpoint.

**At mount** (`intent_recover`, after `metadata_load`). No log: the last
shutdown was clean. A log:

1. If its generation equals the loaded content file's, its records are
   applied in order, stopping at the first line that is incomplete or fails
   its CRC. If it is older (the content file was saved but the log not yet
   cut) it is ignored. If it is newer than every usable content copy, a
   warning is printed and it is not applied.
2. `reconcile_sizes`: each file's recorded size is compared with `lstat` of
   its real file; the real size wins (a file whose real file cannot be seen
   keeps its record). This covers appends that were never logged because the
   block count did not change, and a truncate caught halfway.
3. `state_rebuild_allocators` rebuilds every drive's allocator from the file
   records, so positions are neither leaked nor handed out twice whatever the
   log held; files that grew are given positions.
4. Every position touched by steps 1–3 (old and new ranges of anything
   created, removed, resized or moved) is collected in `recover_dirty`, and
   `main` marks them dirty along with the saved bitmap.

Then a checkpoint is taken and a fresh log opened before serving.

**What is not covered.** A block overwritten in place dirties its position
only in memory. If the process dies before the next bitmap save, that
position's parity is out of date with nothing on disk to say so. The mount
after an unclean shutdown says this and asks for a repair; it does not run
one itself.

The bitmap file is binary: `LRBM` magic, word count, `uint64` array in host
byte order. It is not portable across machines of different endianness. A
file with a bad magic, a word count that does not match its size, or a short
read is unusable: `journal_bitmap_load` returns -1 and every level is taken
out of use and rewritten.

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
   connection in progress, joins the thread; a rebuild or scrub in progress
   returns and its client is told `error … the filesystem is unmounting`;
4. `journal_flush`, then `journal_done` (joins the worker and the signal
   scrub thread; removes the bitmap file if nothing is left stale);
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
kill -USR1 $(pidof liveraid)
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

A filesystem mounted in the background has its stderr redirected to
`/dev/null`, so the signal still runs the scrub but the result line is lost;
use the control socket (`scrub`, `scrub repair`), which returns the result to
the caller.

**Repair** (`SIGUSR2`) does the same walk but overwrites any mismatched parity
blocks with the correct values:

```sh
kill -USR2 $(pidof liveraid)
```

```
repair: 4096 positions checked, 12 mismatches, 12 fixed, 0 read errors
```

Use repair after an unclean shutdown, to fix positions overwritten in place
after the last bitmap save. A new or replaced parity level does not need one:
it is written by the resync (see [Parity levels in use](#parity-levels-in-use)).

**Implementation note:** `parity_scrub` holds `parity_lock` exclusively for
one position at a time, and `state_lock` for reading while it reads the data
blocks. A mismatch is checked against the journal after a `write_lock`
handshake (see [Locks](#locks)): if the position is dirty, being drained or
stale it is counted as pending (`positions_pending`), not as a mismatch, and
left to the drain. Nothing is held between positions, so the drain is delayed
by at most one position's check and writes hardly at all. Only one
scrub or repair runs at a time (`journal_scrub_begin`); a second request gets
`error a scrub is already running` on the socket, or is dropped with a
message when it came by signal. A scrub is abandoned at unmount.

Both operations are also available via the control socket while mounted.
The socket path is `<first_content_path>.ctrl`:

```sh
echo "scrub"        | nc -U /var/lib/liveraid/liveraid.content.ctrl
echo "scrub repair" | nc -U /var/lib/liveraid/liveraid.content.ctrl
```

Socket response: `done CHECKED MISMATCHES errors=N` (scrub) or
`done CHECKED MISMATCHES fixed=N errors=N` (repair).

Other socket commands: `rebuild DRIVE` and `rebuild-overwrite DRIVE` (what
`liveraid rebuild -d DRIVE` and `… -o` send). One command per connection. A
connection that sends nothing is dropped after 10 s, and one whose reader
stops reading after 30 s; a client that goes away ends the command it started.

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

If any block cannot be recovered the whole request fails with `EIO`.

A parity block that cannot be read, or that lies beyond the end of its file,
makes that level unusable at that position; it is never taken as zeros.

**Precondition:** parity must be current for the affected positions.
Positions known not to be (dirty, being drained, stale, or loaded from the
bitmap file) are refused. Positions overwritten in place after the last
bitmap save before a crash are not known: run a repair (`kill -USR2`) after
an unclean shutdown before relying on recovery.

### Drive failure handling

When a drive is physically missing or returns errors, LiveRAID degrades
gracefully at the file level:

**Read-only access (transparent):** If `open(2)` on the real file fails with
`ENOENT`, `EIO`, or `ENXIO`, and the file was opened `O_RDONLY`, and parity is
configured, `lr_open` allocates an `lr_fh_t` with `fd = -1` and stores its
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

**Write access:** Opening a file on a dead drive for writing fails with the
underlying error (`ENOENT` when its real file is gone), as do `truncate`,
`chmod`, `chown`, `utimens`, `rename` and `setxattr`; the file must be rebuilt
before it can be changed. `unlink` works (the record is dropped and its
positions marked dirty) unless the file is open: libfuse then renames it to a
hidden name first, and that rename fails.

**Directory rename:** `lr_rename` on a directory renames the backing
directory on every drive that has one, creating the destination's parents
where needed and undoing the drives already done if one fails, then re-keys
every file, directory record and symlink at or below the old path
(`state_rename_tree`). The destination may be an empty directory (it is
replaced, as `rename(2)` does); a non-empty one gives `ENOTEMPTY`, a file or
symlink `ENOTDIR`, a path inside the source `EINVAL`. A drive that is missing
at the time is not renamed: its files keep their old real paths.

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
checked against the union first). When a file create, rename or `mkdir` makes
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
# version: 1
# generation: 42
# blocksize: 262144
# parity_levels: 2
# parity_valid: 1 2
# drive_next_free: 1 2792
# drive_next_free: 2 4
file|1|/movies/foo.mkv|734003200|0|2792|1706745600|0|100644|1000|1000
file|2|/docs/a.pdf|1048576|0|4|1706745601|0|100600|1000|1000
dir|/movies|40755|1000|1000|1706745600|0
dir|/docs|40700|1000|1000|1706745601|0
symlink|/docs/latest|/docs/a.pdf|1706745602|0|1000|1000
# crc32: A3F1CC02
```

Header lines (before `file|`, `dir|`, and `symlink|` records):

- `# version: N` — format version. A file with a higher version than this
  build writes is refused.
- `# generation: N` — incremented by every save. Among several copies the
  highest generation that passes its checksum is the one loaded, and the
  intent log names the generation its records follow.
- `# blocksize: BYTES` — must equal the configured block size; a mismatch
  refuses the mount (every position would mean a different byte range).
- `# parity_levels: N`, `# parity_valid: L …` — see
  [Parity levels in use](#parity-levels-in-use).
- `# drive_next_free: NAME N` — high-water mark of the position allocator for
  drive `NAME`; one line per drive, in config order. The order is compared
  with the config at load.
- `# drive_free_extent: NAME START COUNT` — a free position extent for drive
  `NAME`; zero or more lines per drive, produced when positions are freed by
  `unlink` or `truncate`. Extents are restored to the per-drive allocator on
  load so freed positions can be reused.

File fields: `file|DRIVE|VPATH|SIZE|PARITY_POS_START|BLOCK_COUNT|MTIME_SEC|MTIME_NSEC|MODE|UID|GID`

Directory fields: `dir|VPATH|MODE|UID|GID|MTIME_SEC|MTIME_NSEC`

Symlink fields: `symlink|VPATH|TARGET|MTIME_SEC|MTIME_NSEC|UID|GID`

- `VPATH` and `TARGET` are escaped so a name can never be mistaken for a field
  or record delimiter: backslash is written as `\\`, `|` as `\p`, and newline
  as `\n`.
- `MODE` is the full `st_mode` value in octal (e.g. `100644` = regular file, `40755` = directory).
- `UID` / `GID` are decimal owner and group IDs.
- Directory records are written for directories that have been explicitly created
  (`mkdir`) or had a metadata operation applied (`chmod`, `chown`, `utimens`).
  `getattr` answers from the record: mode, owner and the stored mtime, which
  changes only with `utimens`; atime and ctime are zero. A directory without a
  record reports the `lstat` of the first backing directory found, or mode
  `0755` and zero times when no drive has one.
- Symlink records carry no drive or parity fields; `getattr` always reports
  `S_IFLNK | 0777` with `st_size` equal to `strlen(target)`.
- A record with missing fields is skipped on load. A file record that names a
  drive the config does not have refuses the mount: dropping it would free
  its positions and, at the next save, erase it.

The `# crc32:` footer is the IEEE 802.3 CRC32 of everything before that line.

**Load** (`metadata_load`). Every configured path is read in full and checked:
the footer must be present and match. The valid copy with the highest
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
│   ├── test_config.c   # config_load: valid configs, error paths, defaults
│   ├── test_journal.c  # journal worker: flush drains; requests are not lost while busy;
│   │                   # drain chunk split; journal whose worker never started;
│   │                   # bitmap file load/save; one scrub at a time
│   ├── test_parity.c   # encoding matrix; update/recover on real files; unreadable
│   │                   # blocks; added drive; stale positions; per-level failure,
│   │                   # parking and resync; level checks at open; scrub scope
│   ├── test_lock.c     # instance lock: exclusive; waits for a stopping holder;
│   │                   # grace period for a holder that is exiting
│   ├── test_intent.c   # intent log: replay, torn tail, generation mismatch,
│   │                   # size reconciliation, allocator rebuild
│   └── integration.sh  # live FUSE tests (see AGENTS.md)
└── src/
    ├── main.c          # Entry point: arg parse, rebuild dispatch, instance lock,
    │                   # load + intent recovery + parity level check + first
    │                   # checkpoint, signal handlers, fuse_main
    │                   # (threads are started later, by lr_init in fuse_ops.c)
    ├── lock.h/c        # Instance lock on <content>.lock (flock; running/stopping)
    ├── intent.h/c      # Intent log <content>.log: append, sync, reset, recovery
    ├── config.h/c      # INI-style config parser
    ├── state.h/c       # In-memory state, file table (lr_hash),
    │                   # file list (lr_list), dir table/list,
    │                   # symlink table/list, drive selection,
    │                   # per-drive position index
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
    │                   # newest valid copy wins); 11-field file records with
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
    │                   # (parity drain, checkpoint, stale and per-level stale
    │                   # positions, resync of levels not in use, scrub thread)
    ├── rebuild.h/c     # Drive rebuild from parity
    │                   # (try_live_rebuild via ctrl socket; offline fallback
    │                   # under the instance lock; -o to replace present files)
    └── ctrl.h/c        # Unix domain socket control server
                        # (live rebuild with re-check before rename, scrub,
                        # repair; timeouts; stops at unmount)
```

Runtime dependencies: `libfuse3`, `libisal`. No external source trees required.
