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
leaves every existing parity block valid. Reordering the `data` lines does
not: it changes the drives' indices, so all parity must be recomputed.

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
needs capacity equal to `max(drive[d].next_free) × block_size` — roughly the
size of the single largest drive, not the total data across all drives. See the
[Storage overhead](README.md#storage-overhead) section in README.md for
guidance on parity capacity planning and block size selection.

### Write-back journal

The following operations mark parity positions dirty:

| Operation | Positions marked dirty |
|-----------|------------------------|
| `write` | Blocks touched by the write, plus any newly allocated blocks |
| `truncate` (grow) | Newly allocated blocks |
| `write` / `truncate` growth that relocates the file | All blocks at the old positions (so parity there no longer includes the file) and all blocks at the new positions |
| `truncate` (shrink) | Freed blocks (so they are zeroed in parity) |
| `open` or `create` with `O_TRUNC` on an existing file | All blocks the file occupied (the open empties the real file, so they are freed) |
| `unlink` | All blocks the deleted file occupied |

Dirty positions are recorded in a per-bit bitmap (one bit per position).
A background worker thread wakes on a timer (default every 5 seconds, or
sooner if `bitmap_interval` is shorter). On each wake-up it first runs the
periodic save if the save interval has elapsed (see [Crash journal](#crash-journal)
below), then atomically swaps out the current bitmap, replaces it with an empty
one, and drains the old bitmap. `journal_mark_dirty_range` does not signal the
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
a separate thread, each with its own scratch vector, calling
`parity_update_position` under a shared read lock on the state.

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
precomputed Cauchy GF tables, and writes the resulting parity blocks to the
parity files.

On unmount, `journal_flush` is called before saving metadata: it kicks the
worker and blocks until both the bitmap is empty **and** the worker has
finished writing the batch it is currently processing. Parity is therefore
consistent with the data at rest after a clean unmount, except at positions
the drain could not update (below).

#### Stale positions

`parity_update_position` writes nothing and fails when a block that the
position index says exists cannot be read in full: the drive is missing, the
read fails, or the real file is shorter than its recorded size. Encoding such
a block as zeros would replace the only description of it (the old parity)
with one that says it was never there. It also fails when a parity write
fails.

The worker clears a position's bit in the batch it is draining only when the
update succeeds. Bits left over move to a second bitmap, `stale`:

- `journal_flush` waits for the attempt, not for success, so `fsync` and
  unmount do not block on a missing drive.
- Stale positions are retried every 60 s (`LR_STALE_RETRY_S`), and at once
  when a live rebuild finishes (`journal_retry_stale`).
- They are saved with the dirty bitmap, including at unmount, and loaded as
  dirty positions by the next mount.
- `journal_position_stale` reports a position that is dirty, in the batch
  being drained, or stale. `parity_recover_block` returns `LR_RECOVER_STALE`
  for such a position instead of decoding with parity that no longer matches
  the surviving data.
- The count is logged when it changes (`journal: parity is stale at N
  position(s)…`, `journal: parity is current again at all positions`).

`fsync` does not mark the file's own positions dirty (writes already have):
recomputing parity that is current gains nothing, and while a drive is
missing it would turn every fsynced position that drive shares into a stale
one.

### Crash journal

The in-memory dirty bitmap is saved to `<first_content_path>.bitmap` at the
start of each background-worker wake-up cycle, **before** the drain swap-out.
Saving before the drain ensures the file captures the dirty positions that are
about to be processed: if the process crashes after the save but before (or
during) the drain, those positions are re-drained on the next mount.

The save interval is controlled by `bitmap_interval` (default 300 s,
configurable down to 1 s). The worker wakes at `min(drain_interval=5 s,
bitmap_interval)` so the save fires within the configured interval. Metadata
(the content file) is written at the same time. On clean unmount the bitmap
file is deleted, unless stale positions remain; then it holds those.

On remount, if the bitmap file is found:

1. The stored dirty bits are OR-ed into the fresh in-memory bitmap.
2. A message is printed to stderr (`journal: restored dirty bitmap …`).
3. The worker drains those positions — recomputing and writing parity — before
   the first parity-sweep cycle completes.

This bounds the stale-parity window after an unclean shutdown to at most one
save interval. Positions written after the last periodic save but before the
crash are not recorded and will have silently stale parity; running a repair
(`kill -USR2`) after remount detects and fixes them.

### Scrub and repair

**Scrub** (`SIGUSR1`) verifies parity without modifying anything:

```sh
kill -USR1 $(pidof liveraid)
```

The background worker picks up the request at its next wake-up (within
`interval_ms`, default 5 s). It walks every parity position from 0 to
`next_free`, reads all data blocks, recomputes parity via `ec_encode_data`,
reads the stored parity, and compares them byte-for-byte. Results are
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

Use repair after a crash (to fix positions written after the last bitmap save)
or after adding a new parity level (to initialize the new parity file from
existing data).

**Implementation note:** `parity_scrub` reads each data block and the
corresponding parity blocks while holding `state_lock` as a read lock, but
releases it between positions. This means a concurrent write can update a
parity position after it has been checked; such a position will not be
reported as mismatched even if it was stale at the time the scrub began.
This is an intentional design trade-off: holding the lock for the entire scrub
would block all writes.

Both operations are also available via the control socket while mounted.
The socket path is `<first_content_path>.ctrl`:

```sh
echo "scrub"        | nc -U /var/lib/liveraid/liveraid.content.ctrl
echo "scrub repair" | nc -U /var/lib/liveraid/liveraid.content.ctrl
```

Socket response: `done CHECKED MISMATCHES errors=N` (scrub) or
`done CHECKED MISMATCHES fixed=N errors=N` (repair).

### Read recovery

When `pread` on a data file returns `EIO`, `lr_read` attempts to reconstruct
the block from parity:

1. For the known-failed drive, zero-fill its slot as a placeholder.
2. For every other data drive *d*: read the block at the same parity position.
   If drive *d* also returns `EIO`, add it to the failure list (up to *np*
   drives total; if more fail, return `EIO` to the caller).
3. Read the lowest *nfailed* parity levels.
4. Build an *nd×nd* decode matrix from the surviving rows of the Cauchy
   encoding matrix, invert it with `gf_invert_matrix`, and call
   `ec_encode_data` with the resulting decode coefficients to reconstruct all
   failed blocks simultaneously.
5. Copy the recovered block for the originally-requested drive to the read
   buffer, clamped to the file range.

Recovery is attempted block-by-block across the full read range. If any block
cannot be recovered the whole request fails with `EIO`: the kernel treats a
short read as end of file and would hand the caller zeros for the rest.

A surviving drive's block counts as failed when it cannot be read in full
(see [Stale positions](#stale-positions)); a parity block that cannot be read
fails the recovery rather than being taken as zeros.

**Precondition:** parity must be current for the affected positions.
Positions known not to be (dirty, being drained, stale, or loaded from the
bitmap file) are refused. Positions written after the last bitmap save before
a crash are not known: run a repair (`kill -USR2`) after a crash to rewrite
them before relying on recovery.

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
`chmod` and `chown`; the file must be rebuilt before it can be changed.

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

On unmount (FUSE `destroy` callback), after `journal_flush` completes, the
content file is written atomically to every configured `content` path:

```
# liveraid content
# version: 1
# blocksize: 262144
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

- `# drive_next_free: NAME N` — high-water mark of the position allocator for
  drive `NAME`; one line per drive.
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
  Ancestor directories that exist implicitly because files were placed in them
  are not recorded and report mode `0755`, uid/gid `0`, and epoch mtime.
- Symlink records carry no drive or parity fields; `getattr` always reports
  `S_IFLNK | 0777` with `st_size` equal to `strlen(target)`.
- A record with missing fields is skipped on load.

The `# crc32:` footer is the IEEE 802.3 CRC32 of everything before that line.
A mismatch on load prints a warning to stderr but parsing continues.

On mount, the first readable content file is loaded to restore the file table
and parity position allocator. The background journal worker also saves metadata
periodically (default every 5 minutes, configurable with `bitmap_interval`) so
the file table is not stale after an unclean shutdown.

Alongside each periodic metadata save, the in-memory dirty-position bitmap is
written to `<first_content_path>.bitmap` (binary: `LRBM` magic, word count,
uint64 array) **before** the drain runs so the file captures currently-dirty
positions. The array is written in host byte order and is not portable across
machines with different endianness; it is intended only for crash recovery on
the same host. On clean unmount the bitmap file is deleted unless stale
positions remain (it then lists those). On remount,
if the file is present, the stored bits are OR-merged into the fresh bitmap so
stale parity positions are recomputed by the background worker.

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
│   │                   # name escaping, long records
│   ├── test_config.c   # config_load: valid configs, error paths, defaults
│   ├── test_journal.c  # journal worker: flush drains; requests are not lost while busy;
│   │                   # drain chunk split; journal whose worker never started
│   └── test_parity.c   # encoding matrix; update/recover on real files; unreadable
│                       # blocks; added drive; stale positions
└── src/
    ├── main.c          # Entry point: arg parse, rebuild dispatch,
    │                   # init sequence, SIGUSR1/USR2 handlers, fuse_main
    │                   # (threads are started later, by lr_init in fuse_ops.c)
    ├── config.h/c      # INI-style config parser
    ├── state.h/c       # In-memory state, file table (lr_hash),
    │                   # file list (lr_list), dir table/list,
    │                   # symlink table/list, drive selection,
    │                   # per-drive position index
    │                   # lr_file: vpath, real_path, size, parity positions,
    │                   # mtime, mode, uid, gid
    │                   # lr_dir: vpath, mode, uid, gid, mtime
    │                   # lr_symlink: vpath, target, mtime, uid, gid
    ├── lr_hash.h/c     # Intrusive separate-chaining hash map (FNV-1a)
    ├── lr_list.h/c     # Intrusive doubly-linked list
    ├── alloc.h/c       # Per-drive parity-position allocator (sorted free extents + high-water mark)
    ├── metadata.h/c    # Content-file load/save (atomic write, CRC32)
    │                   # 11-field file records with mode/uid/gid; escaped names
    ├── fuse_ops.h/c    # FUSE3 high-level operation callbacks
    │                   # lr_fh_t per-open struct (fd + lr_file pointer) in fi->fh;
    │                   # the pointer follows the file across renames, and a record
    │                   # unlinked while open is freed on the last release
    │                   # lr_do_symlink / lr_readlink: symlink support
    │                   # lr_getxattr / lr_listxattr / lr_setxattr / lr_removexattr:
    │                   # delegated to the real file; directories use every
    │                   # backing directory (dir_*xattr, make_backing_dir)
    │                   # lr_init: FUSE_CAP_HANDLE_KILLPRIV_V2; drop_suid_sgid
    ├── parity.h/c      # Parity file I/O, ISA-L encode/recover wrappers,
    │                   # lr_alloc_vector, parity_update_position,
    │                   # parity_recover_block (multi-drive), parity_scrub
    ├── journal.h/c     # Dirty-position bitmap + background worker thread
    │                   # (parity sweep, periodic save, crash journal, scrub)
    ├── rebuild.h/c     # Drive rebuild from parity
    │                   # (try_live_rebuild via ctrl socket; offline fallback)
    └── ctrl.h/c        # Unix domain socket control server
                        # (live rebuild, scrub, repair; open_count busy-skip)
```

Runtime dependencies: `libfuse3`, `libisal`. No external source trees required.
