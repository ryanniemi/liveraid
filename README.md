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
- **Crash recovery**: namespace changes, and every position whose parity falls behind, are logged as they happen and replayed after an unclean shutdown; the dirty bitmap is saved to disk periodically and restored (see [Unclean shutdown](#unclean-shutdown) for what is and is not covered)
- **One process per array**: a lock file keeps a second mount or an offline rebuild off a mounted array
- **Scrub**: `kill -USR1 <pid>` verifies parity against data; `kill -USR2 <pid>` repairs any mismatches
- **Block checksums**: every data block has a CRC-64; a block that goes bad on its disk without an error is found (by a scrub, or by the parity drain when it reads the block), named with its file, and put back from parity (see [Block checksums](#block-checksums))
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

The whole file table is kept in memory: about 0.5 kB per file (a test with
100,000 files in one directory used 44 MB), plus the dirty bitmap, one bit
per parity position. Mounting that array took about a tenth of a second, a
plain listing of the directory a third of a second.

## Build

```sh
git clone https://github.com/ryanniemi/liveraid
cd liveraid
make
```

The binary `liveraid` is placed in the current directory.

```sh
make test                  # build and run the unit test suite (174 tests, no extra deps)
bash tests/integration.sh  # live FUSE integration tests (requires fusermount3, ~500 MiB /tmp);
                           # LIVERAID_BIN=PATH runs them with another build (make tsan)
make clean                 # remove objects, binary, and test binaries
make install               # /usr/local/bin/liveraid and the example config under
                           # /usr/local/share/doc/liveraid (PREFIX, DESTDIR honoured)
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

# Mount point, used when none is given on the command line
mountpoint /srv/array

# Block size in KiB (default 256); the resulting byte count must be a multiple of 64
#blocksize 256

# Drive selection policy for new files: mostfree | lfs | pfrd | roundrobin
#placement mostfree

# Free space (MiB) below which a drive takes new files only when every drive
# is below it (default 4096)
#minfree 4096

# Seconds between periodic bitmap+metadata saves (default 300, range 1–86400)
#bitmap_interval 300

# Seconds a call into a drive may take before the drive is treated as hung
# (default 30, range 0–3600; 0 = no limit)
#drive_timeout 30
```

**Directives:**

| Directive | Required | Description |
|-----------|----------|-------------|
| `data NAME DIR` | yes (≥1) | Register a data drive. `NAME` identifies the drive in the content file and in its marker (see [Drive and parity identity](#drive-and-parity-identity)): unique, under 64 bytes, printable ASCII without spaces, `\|` or `\\`. `DIR` is the real path on disk. |
| `parity LEVEL PATH` | no | Parity file for the given level (1–6). Levels must be contiguous starting from 1. Level 1 recovers 1 failed drive; each additional level recovers one more. |
| `content PATH` | yes (≥1) | Where to save file metadata. List multiple paths, on different disks, for redundancy: every path is written on each save, and at mount the newest copy that passes its checksum is loaded. The first path's directory also holds the working files `PATH.lock`, `PATH.log` and `PATH.ctrl`, and must be there for the array to mount (see [Files next to the content file](#files-next-to-the-content-file)). |
| `mountpoint PATH` | no | FUSE mount point, used when none is given on the command line. |
| `blocksize KiB` | no | Parity block size in KiB (default 256). Must be a multiple of 64 bytes. |
| `placement POLICY` | no | `mostfree` (default) — most free space; `lfs` — least free space (fill fullest drive first); `pfrd` — weighted random by free space; `roundrobin` — cycle in config order. `mostfree` and `pfrd` divide each drive's free space by one plus the number of files open for writing on it, so files created together spread out instead of all landing on the drive that looked emptiest. Missing and read-only drives are passed over; if the chosen drive refuses the file (full, read-only, quota, permission), the others are tried before the create fails. |
| `minfree MiB` | no | Free space below which a drive is passed over for new files (default 4096, range 0–2³⁰). When every drive is below it, the one with the most space left takes the file. Files that are already on a drive keep growing there whatever its free space. |
| `parity_threads N` | no | Threads used to drain the dirty-parity bitmap in parallel (default 1, max 64). Each thread processes an independent subset of dirty positions. |
| `bitmap_interval N` | no | Seconds between periodic saves of the content file and the dirty bitmap (default 300, range 1–86400). Changes between saves are kept in the intent log (see [Unclean shutdown](#unclean-shutdown)), which each save cuts back: the interval bounds how long it grows and how much a mount after a crash replays. Saves keep to the interval during long parity drains, and writes on the mount do not wait for them. |
| `drive_timeout N` | no | Seconds a call into a data drive may take before liveraid gives up on it (default 30, range 0–3600). The call fails with `EIO` and the drive is treated as missing until the call finishes: its files are read through parity, nothing on it can be created or changed, and new files go to other drives. Without a limit (`0`), a drive that hangs holds up every operation that needs the file table while one of them waits on it (see [Limitations](#limitations)). |

Every path must be absolute. The parity files and content files must all be
different files, none of them a data directory, and the mountpoint must not
be, contain or lie inside any of them. A directive other than `data` and
`content` may be given once; `#` starts a comment at the start of a line or
after a space, so `#` inside a path is kept.

## Drive and parity identity

Each array has a random ID, kept in the content file. At its first mount
every data drive gets a marker file, `.liveraid-drive`, in its directory,
naming the array and the drive. At each mount, and before a rebuild writes to
a drive, the markers are read:

| What is found in the drive directory | What happens |
|---|---|
| This drive's marker | The drive is used. |
| No marker, and the drive has no files | A new drive: the marker is written. |
| No marker, but the drive has files; or the directory is missing | The drive's disk is probably not mounted. The drive is treated as **missing**, with a warning: its files are read through parity, nothing new is put on it, and nothing is read from the directory underneath. |
| Another drive's marker (two disks mounted at each other's places), another array's marker, or a file that is not a marker | The mount is refused. |

A drive that loses its marker while mounted (its disk was unmounted
underneath) is treated as missing from then on. A missing drive whose marker
comes back is taken back into use within a minute. Directories removed or
renamed through the mount while it was missing (or hung) are then removed
from it too, so they do not come back with it; one that holds files the
array does not know of is left where it is, with a message in the log.

Each parity file starts with a 4096-byte header naming the array, the level
and the block size. A parity file that belongs to another array, holds
another level (the parity paths or disks were exchanged), or was written with
another block size refuses the mount, as does a file that is not a liveraid
parity file: using any of them would decode garbage, and rewriting them would
destroy what they hold. A parity file holding only a header is rewritten
freely. Each parity file is locked while an array uses it, so two arrays
cannot share one, and its mode is 0600: parity reveals the data it protects.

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
- A file grows in place when the positions after it are free; when they are
  taken it is moved (to a free range that fits, or the end of its drive's
  position range), and the gap it leaves is only reused by files that fit in
  it. Several files growing at once on one drive push the high-water mark
  up.
- Positions follow a file's apparent size, so a sparse file takes as many
  as its size says. Parity for positions that hold only holes is kept as
  holes in the parity file (where its filesystem can punch them), so it
  takes little space, but it still counts towards the parity file's size.
- Each parity level is a single file, which must fit under the maximum file
  size of the filesystem it is on (16 TiB on ext4 with 4 KiB blocks; use XFS
  or similar for larger arrays).

If a parity file cannot be written (volume full, file-size limit, I/O error)
the write is reported with the reason. A few failed positions are retried; a
level that keeps failing is taken out of use as a whole and rewritten in
full at a later mount. The other levels go on protecting the array, and
reads and writes on the mount are not affected, with one exception: while a
parity volume is out of space (`ENOSPC`, `EDQUOT`), no file is given more
parity positions, so writes and truncates that would grow a file fail with
`ENOSPC` (writes within what files already hold go on). Once a minute
liveraid checks the parity volumes, and when each has room again (64 MiB
plus a few blocks) files can grow, and the failed positions are retried at
once.

Positions whose parity could not be brought up to date are tried again a
minute later, then at doubling intervals up to an hour while tries get none
of them done; at once when a missing drive comes back, room is made on a
full parity volume, or a rebuild asks for it. `fsync` does not wait for these
tries.

Parity writes are made durable (`fdatasync` of each parity file) at the end
of every drain, before the positions are dropped from the bitmap file and
before a waiting `fsync` returns.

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

# Mount in the background (at the config's `mountpoint` when none is given)
./liveraid -c /etc/liveraid.conf

# Unmount (SIGTERM, SIGINT or SIGHUP to the process does the same)
fusermount3 -u /srv/array

# Verify parity and data checksums (read-only, reports mismatches in the
# log: stderr, or syslog for a background mount; see "Messages" below).
# Signal this array's process: `pidof liveraid` would signal every array on
# the machine.
kill -USR1 $(pgrep -f 'liveraid -c /etc/liveraid.conf')

# Repair: put damaged data blocks back from parity and rewrite any
# mismatched parity blocks (use after a machine crash too).
# A `liveraid rebuild` ignores both signals.
kill -USR2 $(pgrep -f 'liveraid -c /etc/liveraid.conf')

# Rebuild a replaced drive from parity.
# Automatically runs live (via socket) if mounted, offline otherwise.
# Files that are present on the drive are left alone; add -o to replace them.
# The drive directory must hold the drive's marker or be a mount point; -i
# allows a plain directory.
./liveraid rebuild -c /etc/liveraid.conf -d 1

# Scrub/repair via control socket (filesystem must be mounted)
echo "scrub"        | nc -U /var/lib/liveraid/liveraid.content.ctrl
echo "scrub repair" | nc -U /var/lib/liveraid/liveraid.content.ctrl
# Stop the scrub or repair running (socket- or signal-started); what a repair
# fixed so far stays fixed, and its client gets "error scrub stopped ..."
echo "scrub-stop"   | nc -U /var/lib/liveraid/liveraid.content.ctrl

# Adopt files put on the drives behind liveraid's back (all, or one directory)
echo "import"       | nc -U /var/lib/liveraid/liveraid.content.ctrl
echo "import /dir"  | nc -U /var/lib/liveraid/liveraid.content.ctrl

# How protected is the array right now?
echo "status"       | nc -U /var/lib/liveraid/liveraid.content.ctrl
```

`status` answers with one line:

```
status levels=2 valid=1,2 parked=- resync=- dirty=0 stale=0 retry_in=0 absent=- hung=- busy=- scrub=0 scrub_pos=- parity_full=0 checksums=on
```

| Key | Meaning |
|-----|---------|
| `levels` | parity levels configured |
| `valid` | levels in use: recovery decodes with them |
| `parked` | levels taken out of use until the next mount (their writes kept failing) |
| `resync` | levels being written in full, as `LEVELS:POSITION/END`, or `-` |
| `dirty` | positions whose parity is waiting to be recomputed (normal for a few seconds after writes) |
| `stale` | positions whose parity could not be recomputed: data unreadable (a drive or file missing) or a parity write failed. Blocks there may not be recoverable. |
| `retry_in` | seconds until the stale positions are tried again |
| `absent` | drives treated as missing (hung ones included) |
| `hung` | drives that did not answer within `drive_timeout`, until they do |
| `busy` | the long command running on the socket: `rebuild:NAME`, `scrub`, `repair`, `import`, or `-` |
| `scrub` | 1 while a scrub or repair runs, whether started on the socket or by a signal |
| `scrub_pos` | how far it has got, as `POSITION/END`, or `-` |
| `parity_full` | 1 while a parity volume is out of space (files cannot grow) |
| `checksums` | `on`; `suspect` after the machine went down, until a repair has checked every position; `partial` when some drives have none (their checksum file could not be used); `off` with no parity |

The socket serves up to four connections at once, one command each. One
long command (`rebuild`, `scrub` or `import`) runs at a time: another one
asked for meanwhile is answered `error busy: a rebuild of drive 1 is
running` (or whichever is running), and `liveraid rebuild` exits 1 on it.
`status` and `scrub-stop` are always answered.

### Mounting at boot

`mount.fuse3` runs `liveraid CONFIG MOUNTPOINT -o OPTIONS`, which liveraid
takes as `-c CONFIG MOUNTPOINT`, so an fstab line works once `liveraid` is
on root's `PATH` (`make install`):

```
/etc/liveraid.conf  /srv/array  fuse.liveraid  allow_other,nofail,x-systemd.requires-mounts-for=/mnt/disk1,x-systemd.requires-mounts-for=/mnt/disk2,x-systemd.requires-mounts-for=/mnt/parity1  0 0
```

Give one `x-systemd.requires-mounts-for` for each data, parity and content
directory, so the array is mounted after them and unmounted before them.
`mount.fuse3` drops `nofail` and `_netdev`; `x-` options never reach it.

As a service instead (foreground, so systemd sees the process):

```ini
[Unit]
Description=liveraid array
RequiresMountsFor=/mnt/disk1 /mnt/disk2 /mnt/parity1 /var/lib/liveraid

[Service]
ExecStartPre=-/usr/bin/fusermount3 -uz /srv/array
ExecStart=/usr/local/bin/liveraid -c /etc/liveraid.conf -f -o allow_other
TimeoutStopSec=600
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

systemd stops it with SIGTERM, which unmounts and saves like `fusermount3
-u`; the final parity drain and save can take a while, hence the long stop
timeout. A daemon that died leaves its mountpoint dead ("Transport endpoint
is not connected") until `fusermount3 -uz MOUNTPOINT` clears it, which the
`ExecStartPre` line does before each start. `allow_other` needs
`user_allow_other` in `/etc/fuse.conf` unless the array runs as root.

### Messages

liveraid writes its messages to stderr. Mounted without `-f` it runs in the
background, where libfuse has pointed stderr at `/dev/null`; there liveraid
sends them to syslog instead (facility `daemon`, identifier `liveraid`), at
`err` for lines that say `ERROR`, `warning` for those that say `WARNING`,
and `notice` for the rest:

```sh
journalctl -t liveraid
```

A message that cannot be passed on at once (syslog not keeping up) is dropped
rather than holding up the filesystem.

### Exit status

The process exits with 0 after a clean unmount. It exits with **2** when it
unmounted but left the array in a state that needs attention: positions whose
parity is out of date, a parity level taken out of use because its writes
failed, or a content file that could not be saved. The last log line says
which. A service manager can treat 2 as a failure to report. It exits with 1
when the mount could not be brought up.

Standard FUSE options (`-d`, `-s`, `-o allow_other`, etc.) are passed through.
liveraid always adds `-o default_permissions`, so the kernel checks every
access against the modes and owners the filesystem reports; it does no checks
of its own, and all real files are accessed with the daemon's credentials.
Use `allow_other` only with that in mind. It also adds `-o max_threads=64`
unless `max_threads` is given: each request waiting on a slow drive holds a
thread, and libfuse's default of 10 is soon used up.

The daemon raises its open-file limit to the hard limit at start: every open
file on the mount holds a descriptor, and each parity update opens one data
file per drive.

### One process per array

An array is owned by one liveraid process at a time. The owner holds a lock
on `<first_content_path>.lock` from before it reads the content file until it
exits; a second mount of the same array, and an offline rebuild while it is
mounted, are refused.

`fusermount3 -u` returns as soon as the filesystem is detached. The process
then saves the content file and the dirty bitmap, brings parity up to date,
and exits (see [Exit status](#exit-status)). A mount or rebuild started in that interval waits for it instead of
reading files that are about to be replaced. Signals sent during the shutdown
are ignored, so a service manager that follows the unmount with SIGTERM does
no harm; because the saves come first, even SIGKILL at that point costs only
the parity drain, which the next mount resumes from the bitmap.

A scrub or repair started by signal begins at once, runs on its own thread
and is abandoned at unmount (one asked for but not yet begun is reported in
the log as not run); a rebuild or scrub running on the control socket is told to stop,
and its client gets an `error ... the filesystem is unmounting` line.

### Unclean shutdown

Between two saves of the content file, every change to the namespace
(create, delete, rename, mkdir, rmdir, symlink, truncate, chmod, chown,
utimens, and each change of the parity positions a file occupies) is appended
to `<first_content_path>.log` as it is made, and so is every range of
positions whose parity falls behind because of a write. A clean unmount
removes the log. If the log is there at mount, the last run did not shut down
cleanly, and liveraid says so and:

1. applies the logged changes on top of the content file;
2. compares each file's recorded size with the real file and takes the real
   one (a file whose drive is missing is left as recorded);
3. marks every position touched by 1 and 2 dirty, together with the logged
   positions and those in the saved bitmap, so their parity is recomputed;
4. adopts files and symlinks found on the drives that are still unknown (see
   [Files the content file does not know](#files-the-content-file-does-not-know)),
   and removes the temporary files of a rebuild that was interrupted.

What this covers: after the daemon is killed or crashes, files created,
deleted, renamed or resized since the last save are as the application left
them, and parity is recomputed wherever it had fallen behind, including
blocks overwritten in place. Log appends are not individually synced;
`fsync` on a file and `fsync` on a directory sync the log (and the backing
file or directories), and it is also synced every few seconds.

What it does not cover: when the machine itself goes down (power, kernel
crash), the last few seconds of log appends that nobody fsynced can be
missing. Namespace changes from those seconds can then be lost, and a block
written in those seconds that did reach its disk can have parity that is
out of date with nothing on disk saying so. After such a crash run a repair
(`kill -USR2`, or `scrub repair` on the control socket) to be sure; the
mount log reminds you. The log records which boot of the machine wrote it,
so liveraid can tell the two cases apart: after the machine went down, the
block checksums are *suspect* until that repair (see
[Block checksums](#block-checksums)).

The periodic save does its disk writes with no lock held that the mount
needs, so writes on the mount do not wait for it, and it is not held up by
a long parity drain: the interval between two saves stays `bitmap_interval`.

### Block checksums

Each data block has a CRC-64 checksum, taken when the parity drain computes
parity from the block, so a checksum always describes the block that parity
describes. They are kept in one file per data drive beside the first content
path (`PATH.sums.1`, `PATH.sums.2`, … in config order): 8 bytes per block,
0.003% of the data at the default 256 KiB block size.

A block that reads back with other bytes than were written (a disk or cable
fault that reports no error) no longer matches its checksum. That is found:

- **by a scrub**, which reads every block. The log names the drive, the file
  and the offset, and says whether parity can restore the block. A scrub
  writes nothing; a repair writes the restored block back to its drive (the
  file's other blocks are untouched) and makes the parity agree. Where parity
  cannot restore the block (more blocks bad at one position than there are
  parity levels, or parity that agrees with the bad data), the repair keeps
  the data as it reads and says so: restore that file from a backup.
- **by the parity drain**, which reads every drive's block at a position
  when one of them was written. A block that was not written and no longer
  matches is not taken into parity: the position is set aside, the block is
  restored from parity (which still describes it as it was) and written
  back, and the drain carries on. With one parity level and another drive's
  block at the position written since, parity cannot restore it; the drain
  logs an error naming the file, keeps the block as it reads, and goes on.
- **by a degraded read or a rebuild**: a block rebuilt from parity is checked
  against its checksum. If it does not match (another drive's block it was
  rebuilt from is bad), the read fails with `EIO` and the rebuild counts that
  file as failed, rather than hand out wrong bytes.

A scrub reports a position where a checksum does not match as a mismatch,
like one where parity does not match, and adds the number of damaged blocks
to its summary line in the log.

After the machine itself goes down, a block written in its last seconds can
differ from its checksum without being damaged (the log that would have
said so was lost). Until a repair has checked every position, the checksums
are *suspect* (`checksums=suspect` in `status`): a block that does not match
is taken as written, its checksum is recomputed, and nothing is restored.
The repair after such a crash, which the mount log asks for, makes them
trusted again. A daemon that was killed or crashed on a machine that kept
running does not make them suspect.

Blocks without a checksum (on an array whose out-of-date positions were
unknown at mount, a drive whose checksum file was lost, or a new drive) get
one when parity is next computed at their position, or from a scrub where
parity agrees with them.

### Files next to the content file

| File | Purpose |
|------|---------|
| `PATH.lock` | Instance lock; holds `running PID` or `stopping PID`. Safe to leave; never delete it while a liveraid process is running. |
| `PATH.log` | Intent log (see above). Present while mounted; removed by a clean unmount. |
| `PATH.bitmap` | Positions whose parity is out of date. Written at each periodic save and at unmount (empty when nothing is out of date), beside **every** content path. |
| `PATH.sums.N` | Block checksums of the Nth data drive (see [Block checksums](#block-checksums)). Losing them loses no data: they are computed again. |
| `PATH.ctrl` | Control socket (rebuild, scrub, import, status); only the owner may connect. |

`PATH` is the first `content` path, except for the bitmap. Its directory must
be there for the array to mount; if its disk is gone, put another `content`
line first.

At mount the copies of the bitmap that are there are merged. A copy that
cannot be read, or no copy at all on an array that holds data, means the
out-of-date positions are unknown: all parity is then recomputed, and nothing
is recovered from it until that is done.

If a content path, or a parity file, lies inside a data directory, its name
(and those of the files beside it) is reserved there: it is not shown in the
mount, cannot be created, renamed onto or used as a directory or symlink name
(`EPERM`), and is never adopted. So is `.liveraid-drive` at the top of every
drive.

### Files the content file does not know

The namespace is the content file. A file that is on a drive but not in it
— there before the drive joined the array, written into a data directory
behind liveraid's back, or made after the last save by a process that was
then killed — is **adopted**: it gets a record with its size, mode, owner and
mtime, and parity positions that are computed at the next drain. A real
symlink becomes a symlink record (liveraid keeps symlinks only in the content
file) and the real symlink is removed. Other file types (FIFOs, sockets,
devices) are left alone.

Adoption happens:

- at mount, on a drive that joins the array (no marker, no files recorded),
  and on every drive after an unclean shutdown;
- when a file is created through the mount over such a file: the create opens
  the adopted file as an existing one (an `O_EXCL` create fails with
  `EEXIST`);
- when `rmdir` finds such files in the directory: it fails with `ENOTEMPTY`
  and they appear in the mount, to be dealt with;
- on demand: `import` or `import /dir` on the control socket answers
  `done FILES SYMLINKS skipped=N`.

A name already taken (the same path on two drives keeps the first, a path
under a file or symlink) is left alone and reported. liveraid's own files,
libfuse's `.fuse_hidden*` files and rebuild temporary files are never
adopted, nor is anything on another filesystem mounted inside a data
directory.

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

In these lines a backslash in a file name is shown as `\\` and a newline as
`\n`, so every line is one reply.

Files that are currently open, or that were touched, renamed or removed
while being reconstructed, are skipped with `skip PATH busy`; files that are present on
the drive are skipped with `skip PATH present` (see below). Both are counted
in the `skipped=N` summary. Busy files can be rebuilt in a subsequent run once
they are closed.

The files go to the directory the running process has for the drive. The
client sends the directory its own config names, and if that differs (a
replacement disk mounted somewhere else and the `data` line edited, say) the
rebuild is refused: unmount, mount with the new config, then rebuild. A
changed `data` line takes effect only at the next mount.

Interrupting the client (Ctrl-C) stops the rebuild at the block it is on:
files finished so far stay, the one in progress is discarded, and the next
run carries on from there (the finished files are present and skipped).

Exit status is 0 if no files failed, 1 if any failed, the run was refused
(another long command was running, or the drive's directory differs), or it
was cut short (the filesystem was unmounted, or the connection was lost).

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
   `parity_recover_block` into a temporary file (`.lr-rebuild.XXXXXX`) in
   the directory of its final location, and syncs it. Blocks of zeros are
   left as holes, so a sparse file comes back sparse.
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
So is a block that does not match its checksum once rebuilt, because a block
of another drive it was rebuilt from is damaged (`fail PATH checksum mismatch
at block N` live): see [Block checksums](#block-checksums).
A live rebuild first waits for pending parity updates; an offline rebuild
honours the bitmap file left by a crash or by an unmount with a drive missing.

**The target must be the drive's disk.** Before writing anything, the
rebuild reads the drive's marker (see
[Drive and parity identity](#drive-and-parity-identity)). Another drive's or
another array's marker is refused. With no marker, the drive directory must
exist and be a mount point: a replacement disk mounted there. A rebuild never
creates the drive directory, and refuses an unmarked plain directory, because
that is what an unmounted disk's mountpoint looks like, and the files written
there would land on the filesystem underneath. To rebuild into a plain
directory on purpose, pass `-i` (live, the command is `rebuild DRIVE init`).
The marker is written before the first file.

After a live rebuild the drive is taken back into use at once, if it was
treated as missing. After an offline one, mount as usual.

## Array management

### Adding a data drive

1. Register the new drive in the config by adding `data N /mnt/diskN/` **after
   the existing `data` lines**.
2. Unmount and remount. New files will be placed on the new drive according to
   the placement policy; existing files are unaffected. Files already on the
   new drive are adopted (see
   [Files the content file does not know](#files-the-content-file-does-not-know)),
   and their parity is computed in the background.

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
- Block checksums find a damaged block only where its checksum and parity
  still describe it as it was. A block damaged between its own write and
  the next drain (a few seconds) is checksummed as damaged and goes
  unnoticed. More bad blocks at one position than there are parity levels
  cannot be restored, and with one level, neither can a bad block that the
  drain meets beside a block written on another drive: those are logged
  with their files and kept as they read. Checksums cover file data only: not
  metadata, symlinks or extended attributes, and not parity itself (a
  scrub compares parity with the data instead). After the machine goes
  down, a block damaged before the repair has checked it is taken as
  written (see [Block checksums](#block-checksums)).
- After the machine itself goes down (power, kernel crash), a block written
  in the last few seconds before it, whose data reached the disk before the
  log recording its position did, may have stale parity that nothing on disk
  records (see [Unclean shutdown](#unclean-shutdown)). Recovering such a
  block gives silently wrong data until a repair (`kill -USR2`) has fixed
  the parity. A daemon that is killed or crashes on a machine that keeps
  running does not have this problem.
- Parity is updated in the background: after a write returns, the positions
  it touched are out of date until the next drain (every 5 seconds) or until
  `fsync` is called on any file, which waits for the positions that were out
  of date when it was called (not for writes others make meanwhile). Closing
  a file does not wait. `fsync` returns success even where parity could not
  be brought up to date (a drive missing, a parity write failing): the data
  is on its disk; `status` on the control socket, the log and the exit status
  say where parity is behind.
- Read recovery requires parity to be current for the affected position.
  Positions that liveraid knows are not current (waiting to be recomputed, or
  recorded in the bitmap file) are refused: reads return `EIO` and rebuild
  reports the file as failed.
- While a drive is missing, parity cannot be recomputed at the positions its
  files occupy. If data on another drive at one of those positions is changed
  or deleted in the meantime, the missing drive's block there can no longer be
  recovered, and the changed data is not protected until the drive is back.
  liveraid reports this (`journal: WARNING: parity is stale at N position(s)`,
  and `stale=N` in `status`), leaves
  the old parity alone, and retries once the data returns; the affected
  positions survive an unmount in the bitmap file. Rebuild a failed drive
  before writing much to the array.
- Multi-drive recovery is limited to as many simultaneous failures as there
  are parity levels *in use*. A level that is being written in full (new,
  replaced, back after being away, or after the drive order changed) does not
  count until that is done, and the pass starts over at each mount.
- A data drive that hangs (rather than fails) is waited for up to
  `drive_timeout` seconds (default 30) by whatever calls it first, and by
  everything else that needs the file table meanwhile; after that it is
  treated as missing until the call it hung on finishes. A call that
  finishes after liveraid gave up on it is undone where it can be (a file
  it created is removed, a rename put back); a truncate or attribute change
  that lands late is not, and is logged. Reads of files on the drive by a
  program that already has them open wait for the drive (they hold no
  lock). A parity volume that hangs is not covered: the drain, `fsync` and
  unmount wait for it. With `drive_timeout 0` a hung data drive holds up
  `fsync` and the final drain at unmount, and an operation that changes
  something on it holds up everything that needs the file table. The
  content file and bitmap are saved before the final drain, so killing the
  process then loses no metadata.

**Filesystem**
- No hard links. FIFOs, sockets and device nodes cannot be created either
  (`mknod` is not implemented).
- A path, joined to a drive's directory, must fit in 4095 bytes on every
  drive: creates and renames past that fail with `ENAMETOOLONG`. A drive
  moved to a longer directory so that some of its files no longer fit is
  refused at mount.
- For a directory that was created with `mkdir` through the mount, or has had
  its mode, owner or time changed, liveraid stores mode, owner and mtime; the
  stored mtime moves when entries are created, removed or renamed in it
  (this is not logged, so a crash can lose it), and atime and ctime are
  reported equal to it. Such a directory exists even when its only backing
  directory was on a drive that is missing, and `rebuild` makes it again.
  Other directories report the attributes of the first backing directory
  found, or mode 0755 and epoch times when no drive has one.
- Real files are kept readable and writable by the daemon's user (mode at
  least 0600, directories 0700), since parity must read every file; the mount
  reports, and the kernel enforces, the mode that was set.
- Nothing on a missing drive can be changed: its files can be read (through
  parity), but opening one for writing, truncating, deleting, renaming it or
  changing its mode, owner or times fails with `EROFS`, and so does renaming a
  directory that holds files on it. Use `rebuild` to restore the drive first.
- `O_DIRECT` opens work, with the kernel page cache bypassed; liveraid itself
  reads and writes the real file through its own cache.
- A file stays on the drive chosen when it was created and must fit there:
  a write that fills that drive fails with `ENOSPC` even if others have room,
  while `df` on the mount reports the free space (and free inodes) of all
  drives together: each filesystem once, missing drives left out.
  `minfree` and the placement weighting make this less likely, not
  impossible.
- Inode numbers (`st_ino`, and `d_ino` in listings) are stable: a file,
  directory or symlink keeps its number through renames, remounts and
  crashes, and a number is not given to anything else. The exception is a
  directory that exists only on a drive (made there directly, not through
  the mount or by `import`): its number comes from its path, and changes if
  it is renamed, which also gives it a record and a number of its own.
- Replacing a file by renaming another over it is not quite atomic for a
  process opening the name at that moment: when two such renames land
  during one open, the open can fail with `ESTALE` (about once in 100,000
  opens under a loop that renames over the name as fast as it can; the
  kernel retries once). Reads and writes through handles already open are
  not affected.
- A file can have at most 2³² − 2 blocks (positions are 32-bit): about
  1 PiB at the default 256 KiB block size, 4 TiB at 1 KiB. A truncate or
  write beyond that fails with `EFBIG`.
- Live rebuild skips files that are currently open; a subsequent `rebuild` run
  (or remount) is needed to recover them.
- Extended attributes are not reconstructed by `rebuild`; run `rsync --xattrs`
  or equivalent after rebuild to restore them. While a drive is missing, its
  files report no extended attributes.
- Symlinks cannot carry extended attributes.
- A file unlinked while open loses its name at once, as on any filesystem,
  and reads, writes, `ftruncate`, `fstat` and `fsync` through its handles
  keep working; `fchmod`, `fchown` and `futimens` on it fail with `ENOENT`
  (libfuse looks the file up by its name). Names made of `.fuse_hidden` and
  16 hexadecimal digits are libfuse's: they cannot be created, and renaming
  a file to one removes it.
- `rename` supports `RENAME_NOREPLACE`; an exchange or whiteout fails with
  `EINVAL`.

**Allocator**
- Deleted files' positions are reused, across remounts too: the free
  positions are worked out from the file records at each mount. The parity
  file is never truncated; its size is bounded by the high-water mark of
  positions ever allocated.

## License

MIT — see [LICENSE](LICENSE).

For a detailed description of the implementation, see [INTERNALS.md](INTERNALS.md).
