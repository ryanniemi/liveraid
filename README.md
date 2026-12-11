# LiveRAID

> [!WARNING]
> **LiveRAID is experimental software. It will probably eat your data.**
> Do not use it for anything you care about. There are known limitations around
> crash recovery, the allocator never compacts freed space, and the codebase has
> not been stress-tested. A code review in December 2026 found over 200 defects;
> the most serious are fixed, and the rest are listed in
> [KNOWN_ISSUES.md](KNOWN_ISSUES.md). Use a mature solution (ZFS, mdadm,
> SnapRAID) for real data protection.

A FUSE filesystem that merges multiple data drives of any size into a single
namespace, with live parity computed in the background. Unlike traditional
striped RAID, files are stored whole on a single drive — so if you lose more
drives than you have parity levels, only the files on those specific drives are
gone. Everything on the surviving drives remains fully intact and directly
readable. Parity is kept current via a write-back journal: writes go
immediately to the data drive, and a background thread computes and writes
parity asynchronously.

Because files are placed on individual drives rather than striped across all of
them, drives can be different sizes and a new drive can be added to the array
simply by registering it in the config — no rebalancing or resilvering needed.
Parity protection can also be scaled up or down at any time by adding or
removing parity files and updating the config.

Uses Intel ISA-L (`libisal`) for Cauchy-matrix GF(2⁸) erasure coding.

### The key difference from traditional RAID

Traditional striped RAID (RAID-5, RAID-6, etc.) spreads every file's data
across all drives. This means that if you lose more drives than you have parity
levels, **every file on the entire array becomes unrecoverable** — even files
that had nothing to do with the failed drives.

LiveRAID stores each file whole on a single drive. Parity is still computed
across the array and can recover any drive's contents, but critically: losing
more drives than you have parity levels only affects **the files that were
physically on those specific drives**. All files on the surviving drives remain
fully intact and directly readable — no recovery needed. You lose some files,
not everything.

For example, with 10 data drives and 1 parity drive:
- **RAID-5**: lose any 2 drives → entire array unrecoverable
- **LiveRAID**: lose any 2 drives → files on those 2 drives unrecoverable, files on the other 8 drives untouched

This makes LiveRAID a better fit for large media collections and archival
storage where total array loss is a worse outcome than partial file loss.

## Features

- **Drive merging**: up to 250 data drives under a single mount point (like mergerfs)
- **Any underlying filesystem**: each data drive can use any filesystem (ext4, XFS, btrfs, etc.) — no uniformity required
- **Mixed drive sizes**: drives can be any capacity — no requirement to match sizes
- **Easy expansion**: add a drive by registering it in the config; no rebalancing required
- **Adjustable parity**: scale from 1 to 6 parity levels at any time by adding or removing parity files; a new level is filled in the background and used once complete
- **Erasure coding**: ISA-L Cauchy-matrix GF(2⁸) with AVX2 acceleration
- **Whole-file placement**: each file lives entirely on one drive (like UnRAID)
- **Live parity**: dirty blocks queued in a bitmap; background thread drains it
- **Transparent read recovery**: up to *np* simultaneous drive failures reconstructed from parity
- **Transparent open on dead drive**: read-only opens succeed even when a drive is missing, routing immediately to parity recovery (no user-visible error)
- **Full metadata survival**: file and directory mode, uid, gid, and mtime are stored in the content file and served from stored state when the backing drive is unavailable
- **Offline rebuild**: `./liveraid rebuild -c CONFIG -d DRIVE_NAME` reconstructs all files on a replaced drive from parity, restoring permissions and timestamps
- **Live rebuild**: if the filesystem is mounted, `liveraid rebuild` automatically connects via a Unix domain socket and rebuilds without unmounting; files currently open are skipped and reported
- **Crash recovery**: namespace changes are logged as they happen and replayed after an unclean shutdown; the dirty bitmap is saved to disk periodically and restored (see [Unclean shutdown](#unclean-shutdown) for what is and is not covered)
- **One process per array**: a lock file keeps a second mount or an offline rebuild off a mounted array
- **Scrub**: `kill -USR1 <pid>` verifies parity against data; `kill -USR2 <pid>` repairs any mismatches
- **Persistent metadata**: content file saved atomically on unmount and periodically (default every 5 min, configurable)
- **CRC32 integrity**: a content file that is truncated or corrupt is never loaded; with several content paths the newest intact copy is used
- **Per-level parity health**: a parity file that is missing, replaced or failing is taken out of use on its own, rewritten in full when it is back, and the remaining levels keep protecting the array
- **Drive selection**: `mostfree` (default), `lfs`, `pfrd`, or `roundrobin`
- **Symlink support**: create and read symlinks; metadata-only (no parity)
- **Extended attributes**: `setxattr`/`getxattr`/`listxattr`/`removexattr` delegated to the underlying drive filesystem; a directory's attributes are kept on every drive that holds that directory

## Requirements

- Linux with FUSE3 kernel support
- `libfuse3-dev` (`apt install libfuse3-dev`)
- `libisal-dev` (`apt install libisal-dev`) — Intel ISA-L erasure coding
- gcc, make, pkg-config

## Build

```sh
git clone https://github.com/ryanniemi/liveraid
cd liveraid
make
```

The binary `liveraid` is placed in the current directory.

```sh
make test                  # build and run the unit test suite (108 tests, no extra deps)
bash tests/integration.sh  # live FUSE integration tests (requires fusermount3, ~500 MiB /tmp)
make clean                 # remove objects, binary, and test binaries
```

## Configuration

Copy `liveraid.conf.example` and edit it:

```ini
# Data drives: "data NAME DIR"
data 1 /mnt/disk1/
data 2 /mnt/disk2/
data 3 /mnt/disk3/

# Parity files: "parity LEVEL PATH" (up to 6 levels, contiguous from 1)
parity 1 /mnt/parity1/liveraid.parity
parity 2 /mnt/parity2/liveraid.parity

# Content file (metadata; list multiple for redundancy)
content /var/lib/liveraid/liveraid.content
content /mnt/disk1/liveraid.content

# Mount point
mountpoint /srv/array

# Block size in KiB (default 256); the resulting byte count must be a multiple of 64
#blocksize 256

# Drive selection policy for new files: mostfree | lfs | pfrd | roundrobin
#placement mostfree

# Seconds between periodic bitmap+metadata saves (default 300, range 1–86400)
#bitmap_interval 300
```

**Directives:**

| Directive | Required | Description |
|-----------|----------|-------------|
| `data NAME DIR` | yes (≥1) | Register a data drive. `NAME` is used in the content file; `DIR` is the real path on disk. |
| `parity LEVEL PATH` | no | Parity file for the given level (1–6). Levels must be contiguous starting from 1. Level 1 recovers 1 failed drive; each additional level recovers one more. |
| `content PATH` | yes (≥1) | Where to save file metadata. List multiple paths, on different disks, for redundancy: every path is written on each save, and at mount the newest copy that passes its checksum is loaded. The first path's directory also holds the working files `PATH.lock`, `PATH.log`, `PATH.bitmap` and `PATH.ctrl` (see [Files next to the content file](#files-next-to-the-content-file)). |
| `mountpoint PATH` | yes | FUSE mount point. |
| `blocksize KiB` | no | Parity block size in KiB (default 256). Must be a multiple of 64 bytes. |
| `placement POLICY` | no | `mostfree` (default) — most free space; `lfs` — least free space (fill fullest drive first); `pfrd` — weighted random by free space; `roundrobin` — cycle in config order. |
| `parity_threads N` | no | Threads used to drain the dirty-parity bitmap in parallel (default 1, max 64). Each thread processes an independent subset of dirty positions. |
| `bitmap_interval N` | no | Seconds between periodic saves of the content file and the dirty bitmap (default 300, range 1–86400). Lower values shorten the window described under [Unclean shutdown](#unclean-shutdown) at the cost of more frequent disk writes. A save is taken between two parity drains, so a long drain delays it. |

## Storage overhead

### Parity file size

Like traditional RAID-5, **each parity level requires capacity at least equal
to the largest single data drive**. Each drive has its own independent position
namespace, so files on different drives can occupy the same position number.
The parity file needs to cover `max(drive.next_free) × block_size` — dominated
by the drive with the most data, not the total across all drives:

| Array | Largest drive | Parity (1 level) | Parity (2 levels) |
|-------|---------------|------------------|-------------------|
| 5 × 10 TB (balanced) | ~10 TB | ~10 TB | ~20 TB |
| 3 × 8 TB + 2 × 4 TB | 8 TB | ~8 TB | ~16 TB |

Plan your parity drive(s) accordingly — a single parity file needs capacity
equal to the largest data drive, similar to a traditional RAID-5 parity disk —
and leave headroom, because the figure that matters is positions, not bytes:

- Every non-empty file takes a whole number of blocks, so a drive full of
  small files uses more positions than its data would suggest (see
  [Block size](#block-size)).
- A file that grows when the positions after it are taken is moved to the
  end of its drive's position range, and the gap it leaves is only reused by
  files that fit in it. Several files growing at once on one drive push the
  high-water mark up.
- Each parity level is a single file, which must fit under the maximum file
  size of the filesystem it is on (16 TiB on ext4 with 4 KiB blocks; use XFS
  or similar for larger arrays).

If a parity file cannot be written (volume full, file-size limit, I/O error)
the write is reported on stderr with the reason. A few failed positions are
retried; a level that keeps failing is taken out of use as a whole and
rewritten in full at a later mount. The other levels go on protecting the
array, and reads and writes on the mount are not affected.

The parity file is never truncated; its size grows to the high-water mark of
positions ever allocated across all drives. Deleted files' positions are
reclaimed and reused per drive, so it does not grow without bound, but it
does not shrink either.

### Block size

Every file occupies `⌈file_size / block_size⌉` parity positions; the final
block is zero-padded. The average wasted parity space per file is
`block_size / 2`. For a collection of large files this is negligible; for
many small files it adds up.

Each dirty parity position also requires reading one full block from every
data drive to recompute parity (`nd × block_size` bytes of reads per
position update). Smaller blocks reduce this per-update I/O cost.

As a rule of thumb, choose a block size no larger than about one tenth of
your average file size, so last-block rounding waste stays below ~10%:

| Typical file sizes | Suggested block size |
|--------------------|----------------------|
| > 2.5 MiB (movies, ISOs, backups) | 256 KiB (default) |
| 256 KiB – 2.5 MiB | 64 KiB |
| < 256 KiB | 16 KiB or smaller |

The block size is fixed at array-creation time and stored in the content
file. Mounting with a different `blocksize` is refused; changing it requires
rebuilding the array from scratch.

## Usage

```sh
# Mount in the foreground (useful for debugging)
./liveraid -c /etc/liveraid.conf -f /srv/array

# Mount in the background
./liveraid -c /etc/liveraid.conf /srv/array

# Unmount (SIGTERM, SIGINT or SIGHUP to the process does the same)
fusermount3 -u /srv/array

# Verify parity (read-only, reports mismatches to stderr; a background mount
# has no stderr, so use the control socket below to see the result)
kill -USR1 $(pidof liveraid)

# Repair parity (rewrite any mismatched blocks — use after a crash)
kill -USR2 $(pidof liveraid)

# Rebuild a replaced drive from parity.
# Automatically runs live (via socket) if mounted, offline otherwise.
# Files that are present on the drive are left alone; add -o to replace them.
./liveraid rebuild -c /etc/liveraid.conf -d 1

# Scrub/repair via control socket (filesystem must be mounted)
echo "scrub"        | nc -U /var/lib/liveraid/liveraid.content.ctrl
echo "scrub repair" | nc -U /var/lib/liveraid/liveraid.content.ctrl
```

Standard FUSE options (`-d`, `-s`, `-o allow_other`, etc.) are passed through.

### One process per array

An array is owned by one liveraid process at a time. The owner holds a lock
on `<first_content_path>.lock` from before it reads the content file until it
exits; a second mount of the same array, and an offline rebuild while it is
mounted, are refused.

`fusermount3 -u` returns as soon as the filesystem is detached. The process
then saves the content file and the dirty bitmap, brings parity up to date,
and exits. A mount or rebuild started in that interval waits for it instead of
reading files that are about to be replaced. Signals sent during the shutdown
are ignored, so a service manager that follows the unmount with SIGTERM does
no harm; because the saves come first, even SIGKILL at that point costs only
the parity drain, which the next mount resumes from the bitmap.

A scrub or repair started by signal runs on its own thread and is abandoned
at unmount; a rebuild or scrub running on the control socket is told to stop,
and its client gets an `error ... the filesystem is unmounting` line.

### Unclean shutdown

Between two saves of the content file, every change to the namespace
(create, delete, rename, mkdir, rmdir, symlink, truncate, chmod, chown,
utimens, and each change of the parity positions a file occupies) is appended
to `<first_content_path>.log` as it is made. A clean unmount removes the log.
If the log is there at mount, the last run did not shut down cleanly, and
liveraid says so and:

1. applies the logged changes on top of the content file;
2. compares each file's recorded size with the real file and takes the real
   one (a file whose drive is missing is left as recorded);
3. marks every position touched by 1 and 2 dirty, together with those in the
   saved bitmap, so their parity is recomputed.

What this covers: after the daemon is killed or crashes, files created,
deleted, renamed or resized since the last save are as the application left
them. Log appends are not individually synced; `fsync` on a file and `fsync`
on a directory sync the log (and the backing file or directories), and it is
also synced every few seconds, so after a power failure at most the last few
seconds of namespace changes that nobody fsynced can be missing.

What it does not cover: a block overwritten *in place* after the last bitmap
save. Its position is marked dirty only in memory, so after a crash the
parity there can be out of date without anything on disk saying so. Run a
repair after an unclean shutdown (`kill -USR2`, or `scrub repair` on the
control socket) to be sure; the mount log reminds you.

### Files next to the content file

| File | Purpose |
|------|---------|
| `PATH.lock` | Instance lock; holds `running PID` or `stopping PID`. Safe to leave; never delete it while a liveraid process is running. |
| `PATH.log` | Intent log (see above). Present while mounted; removed by a clean unmount. |
| `PATH.bitmap` | Positions whose parity is out of date. Written at each periodic save and at unmount; removed when nothing is out of date. |
| `PATH.ctrl` | Control socket (rebuild, scrub). |

`PATH` is the first `content` path.

## Rebuild

After replacing a failed drive, use `liveraid rebuild` to reconstruct all
files that belong to that drive from parity.

### Live rebuild (filesystem mounted)

When the filesystem is mounted, `liveraid rebuild` connects to the running
process via a Unix domain socket (`<first_content_path>.ctrl`) and rebuilds
without unmounting. Each file is reconstructed into a temporary file while
the filesystem stays in use; before the temporary file is renamed into place
the running process checks, with writers locked out, that the file has not
been opened, written, truncated, renamed or removed in the meantime. If it
has, the reconstruction is discarded and the file reported as `busy`.

```sh
./liveraid rebuild -c /etc/liveraid.conf -d 1
```

Progress is streamed to stdout:

```
progress 0 3 (starting)
progress 1 3 /movies/foo.mkv
ok /movies/foo.mkv
progress 2 3 /docs/a.pdf
ok /docs/a.pdf
progress 3 3 /photos/img.jpg
skip /photos/img.jpg busy
done 2 0 skipped=1
```

Files that are currently open, or that were touched while being
reconstructed, are skipped with `skip PATH busy`; files that are present on
the drive are skipped with `skip PATH present` (see below). Both are counted
in the `skipped=N` summary. Busy files can be rebuilt in a subsequent run once
they are closed.

Exit status is 0 if no files failed, 1 if any failed or the run was cut short
(the filesystem was unmounted, or the connection was lost).

### Offline rebuild (filesystem unmounted)

If no running process answers on the socket, rebuild takes the array's lock
and works offline, opening the parity files directly:

```sh
fusermount3 -u /srv/array
./liveraid rebuild -c /etc/liveraid.conf -d 1
```

If the array has only just been unmounted, the rebuild waits for the old
process to finish saving. If a process still owns the array but its socket
does not answer, the rebuild refuses to run rather than work underneath it.

Output is one line per file to stderr:

```
rebuild: drive '1' (/mnt/disk1/) — 3 file(s) to reconstruct
rebuild: [1/3] OK   /movies/foo.mkv
rebuild: [2/3] OK   /docs/a.pdf
rebuild: [3/3] FAIL /photos/img.jpg
rebuild: complete — 2 rebuilt, 1 failed, 0 skipped (already present)
```

### Common to both modes

1. Loads the content file to find all files assigned to the named drive.
2. Skips files that are present on the drive, unless `-o` was given.
3. For each remaining file, reconstructs every block via
   `parity_recover_block` into a temporary file (`<name>.lr-rebuild`) next to
   its final location, and syncs it.
4. Restores the file's mode, uid, gid, and mtime from stored metadata.
5. Renames the temporary file to `<drive_dir>/<virtual_path>`.

**Files that are present are left alone by default.** A rebuild is for a
drive that has lost files; a file that is still there may be newer than its
record, and replacing it with a reconstruction would then lose data. To
replace files that are present as well (a drive with silent corruption, say),
pass `-o`:

```sh
./liveraid rebuild -c /etc/liveraid.conf -d 1 -o
```

A file that cannot be reconstructed is reported as failed and nothing is put
in its place; a file already there is left as it is. A block whose parity is
not current is one such case (`fail PATH parity not current at block N` live,
`parity is not current at pos N` offline): see [Limitations](#limitations).
A live rebuild first waits for pending parity updates; an offline rebuild
honours the bitmap file left by a crash or by an unmount with a drive missing.

After a successful rebuild, remount (if needed) — the drive is fully
operational.

## Array management

### Adding a data drive

1. Register the new drive in the config by adding `data N /mnt/diskN/` **after
   the existing `data` lines**.
2. Unmount and remount. New files will be placed on the new drive according to
   the placement policy; existing files are unaffected.

Existing parity stays valid: a drive's weight in each parity level depends only
on its position among the `data` lines, and the new drive holds nothing yet.
For the same reason, do not reorder the `data` lines or insert one in the
middle: that changes which weight each drive has, and no existing parity block
matches any more. liveraid notices at mount (the content file records the
order), stops using all parity, and rewrites every level in full in the
background; **until that finishes nothing can be recovered from parity.**

### Removing a data drive

All files on the drive must be vacated before its `data` line is removed. If
the content file still holds files for a drive that is not in the config, the
mount is refused and nothing is changed: put the line back. (A drive cannot be
renamed either; to the content file a new name is a different drive.)

There is no built-in drive-drain command. The procedure:

1. Copy the files to a location outside the array.
2. Delete them from the array through the FUSE mount (this keeps parity current).
3. Copy them back into the array through the FUSE mount (they will land on
   other drives according to the placement policy).
4. Verify no files remain on the drive.
5. Unmount, remove the `data` line from the config, remount.

**Only the last `data` line can be removed without invalidating parity.**
Removing any other line moves every later drive up one place, which changes
its weight in parity (see above): liveraid detects this at mount and rewrites
all parity in full, and the array is unprotected until that completes. If you
can, vacate and remove the last drive instead, or accept the rewrite and do
not rely on parity until the log says each level is `written in full and in
use`.

If the drive has failed, `rebuild` restores its files into the same drive's
directory; it cannot place them on other drives. Keep the `data` line, point
its directory at a replacement disk (same NAME, new DIR is fine), rebuild
there, and only then vacate the drive with the steps above if you want it gone.

### Adding a parity level

1. Add the new parity line to the config: `parity N /mnt/parityN/liveraid.parity`
   Levels must remain contiguous from 1, so add the next level in sequence.
2. Unmount and remount.

The new level is written in full in the background, a few positions at a time
between parity drains, and is not used for recovery until that pass has
finished: the log says `writing parity level(s) N in full` when it starts and
`parity level(s) N written in full and in use` when it is done. No manual
repair is needed. The pass needs every data drive to be readable; while one
is missing it is put off and retried. It starts over if the filesystem is
unmounted before it completes.

### A missing or replaced parity disk

The content file records which parity levels are in use. A level the array
already has is never created at mount:

- **The parity file is missing or cannot be opened** (its disk is not
  mounted, say): the mount goes ahead without that level and says so. The
  level is recorded as out of use *before* anything is served, so when the
  file comes back at a later mount it is known to have missed changes; it is
  then rewritten in full before being used again. The other levels keep
  working throughout.
- **The parity disk was replaced**: create an empty file at the configured
  path (`touch /mnt/parity1/liveraid.parity`) and mount. An empty parity file
  under an array that holds data is taken as new and written in full.
- **The content file is missing but a parity file holds data**: the mount is
  refused rather than started as a new, empty array. Restore the content
  file, or, to really start over, remove the parity files as well.

### Removing a parity level

Only the highest-numbered level can be removed (levels must remain contiguous).

1. Unmount.
2. Remove the highest `parity N` line from the config.
3. Remount. The unused parity file can be deleted or left in place; it will not
   be opened or written.

## Limitations

This section lists the limits that are part of the design. Defects found by
review and not yet fixed are tracked in [KNOWN_ISSUES.md](KNOWN_ISSUES.md).

**Parity / recovery**
- After an unclean shutdown, blocks that were overwritten in place since the
  last bitmap save may have stale parity that nothing on disk records (see
  [Unclean shutdown](#unclean-shutdown)). Recovering such a block gives
  silently wrong data until a repair (`kill -USR2`) has fixed the parity.
  Changes to the namespace and to file sizes do not have this problem: they
  are logged as they happen.
- The bitmap is saved every `bitmap_interval` seconds, between two parity
  drains. A drain that takes longer than the interval delays the save, so the
  window above can be longer than the configured interval under heavy writing.
- Parity is updated in the background: after a write returns, the positions
  it touched are out of date until the next drain (every 5 seconds) or until
  `fsync` is called on any file, which waits for it. Closing a file does not
  wait.
- Read recovery requires parity to be current for the affected position.
  Positions that liveraid knows are not current (waiting to be recomputed, or
  recorded in the bitmap file) are refused: reads return `EIO` and rebuild
  reports the file as failed.
- While a drive is missing, parity cannot be recomputed at the positions its
  files occupy. If data on another drive at one of those positions is changed
  or deleted in the meantime, the missing drive's block there can no longer be
  recovered, and the changed data is not protected until the drive is back.
  liveraid reports this (`journal: parity is stale at N position(s)`), leaves
  the old parity alone, and retries once the data returns; the affected
  positions survive an unmount in the bitmap file. Rebuild a failed drive
  before writing much to the array.
- Multi-drive recovery is limited to as many simultaneous failures as there
  are parity levels *in use*. A level that is being written in full (new,
  replaced, back after being away, or after the drive order changed) does not
  count until that is done, and the pass starts over at each mount.
- A drive that hangs (rather than fails) can hold up `fsync`, and at unmount
  the final parity drain. The content file and bitmap are saved before that
  drain, so killing the process then loses no metadata.

**Filesystem**
- No hard links. FIFOs, sockets and device nodes cannot be created either
  (`mknod` is not implemented).
- For a directory that was created with `mkdir` through the mount, or has had
  its mode, owner or time changed, liveraid stores mode, owner and mtime; the
  stored mtime changes only with `utimens`, not when entries are added or
  removed, and atime/ctime are reported as zero. Other directories report the
  attributes of the first backing directory found, or mode 0755 and epoch
  times when no drive has one.
- A file whose drive is missing can be read (through parity) and deleted, but
  cannot be opened for writing, truncated, renamed, have its mode, owner,
  times or extended attributes changed, or be deleted while it is open
  (`ENOENT`); use `rebuild` to restore the drive first.
- Renaming a directory while one of the drives holding part of it is missing
  leaves that drive's files recorded under the new name and stored under the
  old one.
- Live rebuild skips files that are currently open; a subsequent `rebuild` run
  (or remount) is needed to recover them.
- Extended attributes are not reconstructed by `rebuild`; run `rsync --xattrs`
  or equivalent after rebuild to restore them. While a drive is missing, its
  files report no extended attributes.
- Symlinks cannot carry extended attributes.

**Allocator**
- Free extents are persisted in the content file as `# drive_free_extent:`
  header lines and restored on remount, so deleted files' positions are reused
  across sessions. The parity file is never truncated; its size is bounded by
  the high-water mark of positions ever allocated.

## License

MIT — see [LICENSE](LICENSE).

For a detailed description of the implementation, see [INTERNALS.md](INTERNALS.md).
