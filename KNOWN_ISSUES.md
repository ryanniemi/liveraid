# Known issues

Findings from the code review of 2026-12-10, made at commit `8ec1460`. Every finding was checked by a second reviewer told to refute it, and all but four were reproduced by running the binary or a test harness.

Each number matches a section in [REVIEW-2026-12-10.md](REVIEW-2026-12-10.md), which gives the trigger, the evidence and a fix sketch. File and line refer to commit `8ec1460` and drift as the code changes.

When an issue is fixed, move its row to [Fixed](#fixed) with a note on how. An issue that is only partly dealt with stays open and is listed under [Partly fixed](#partly-fixed) with what remains.

| Severity | Open | of which partly fixed | Fixed |
|---|---|---|---|
| Critical | 0 | 0 | 1 |
| High | 1 | 1 | 38 |
| Medium | 77 | 9 | 7 |
| Low | 78 | 6 | 14 |

Severity: **critical** is silent data loss or corruption in ordinary use. **High** is data loss, wrong recovered data, or a daemon crash or hang under a plausible condition (a crash, a drive failure, concurrent access, an operator mistake). **Medium** is wrong behaviour or an error-handling hole with real impact. **Low** is minor, or a documentation or test gap.

## Root-cause clusters

Numbers refer to the tables below. Each paragraph describes the code as reviewed; the status line says where it stands now. Most of the critical and high findings come from a small number of design gaps, so fixing the cluster fixes its members.

**A. Parity not refreshed after an in-block shrink (critical).** #1. `lr_truncate` marks only freed whole blocks dirty, so the new last block's parity is never recomputed. Any other drive's file at that position then recovers as wrong bytes, with rebuild reporting `ok`. Small fix. **Status:** Fixed.

**B. The namespace is not crash-safe.** #4, #25, #26, #28, #30, #40; also #119, #120, #210. The content file is written only every `bitmap_interval` and at unmount. `fsync` does not save it, there is no `fsyncdir`, and mount never compares records with the drives. After a crash, fsynced new files vanish (and cannot be recreated: `EEXIST`), deleted files come back reading zeros or another file's data, grown files are truncated by rebuild, and ghost records leave permanent scrub errors. **Status:** Fixed for the namespace (#4, #25, #26, #28, #30, #40) by the intent log and `fsyncdir`. #120 is partly fixed, #119 documented, #210 open. Blocks overwritten in place after the last bitmap save are still not recorded anywhere.

**C. Shutdown ordering and no single-instance lock.** #7, #8, #12, #24, #29, #34, #35, #36, #37; also #63, #64, #66. `fusermount3 -u` returns before `lr_destroy` has drained and saved. The only unmount-time save comes last, after libfuse has restored default signal handling, so SIGPIPE or SIGTERM kills the daemon unsaved. Nothing stops a second daemon or an offline rebuild from running against the same array meanwhile. **Status:** Fixed (#7, #8, #12, #24, #29, #35, #36, #37, #63, #66) by the instance lock, own signal handling and saving before the final drain. #34 is partly fixed: a drive that hangs can still hold up `fsync` and the final drain. #64 open.

**D. Content-file loading and saving trust too much.** #14, #15, #21, #22, #23, #27, #31, #39; also #75, #76, #80, #82, #148, #173, #200, #211. The first content path that opens always wins. A CRC mismatch only warns, a missing footer is not noticed, an unreadable file is treated as a fresh array, and a failed load is a warning; in each case the damaged or empty state is then saved over every good copy. Save errors are ignored. The stored blocksize is never checked, and records for an unknown drive name are silently dropped. **Status:** Fixed for #14, #15, #21, #22, #23, #27, #31, #39. #80 and #200 partly. #75, #76, #82, #148, #173, #211 open.

**E. Parity files are trusted blindly.** #9, #10, #17, #20, #32, #33, #38; also #67, #71, #74, #92, #116. A missing parity file is recreated empty and decoded as zeros, short parity reads are zero-filled, a mount without parity throws away dirty positions, nothing ties a parity file to the content file's generation, recovery never substitutes a higher level for an unreadable one, and one failing level marks the position stale for all levels. A saved bitmap with a position at or above 67,108,864 is silently discarded. **Status:** Fixed for #9, #10, #17, #20, #32, #33, #38, #74: the content file records which levels are in use and a level is rewritten in full before it is trusted again. #67, #71, #92, #116 open.

**F. Races between writes, the drain, scrub and rebuild.** #3, #11, #16, #19; also #61, #62, #72, #95, #106 to #109. Live rebuild checks `open_count` once and later renames over a file that has since been written. `lr_write2` writes before marking dirty, so recovery can decode with changed data. Socket `scrub repair` races the drain and leaves parity stale. Signal-triggered scrub runs inside the journal worker and blocks fsync and saves for its whole duration. Drive I/O under `state_lock` lets one hung drive freeze the mount. **Status:** Fixed for #3, #11, #16, #19, #72 by `write_lock`, `parity_lock` and a scrub thread. #61, #62, #95, #106 to #109 open.

**G. Directory rename and rmdir across drives.** #5, #6; also #43, #44, #56, #57, #110, #121, #124. The directory branch of `lr_rename` does not create the destination parent on each drive, does not check for a non-empty destination, and does not roll back, so a failed `mv` is left half applied and a successful one can merge two directories into duplicate records. **Status:** Fixed for #5, #6, #56. #57 documented only. #43, #44, #110, #121, #124 open.

**H. Read and write path.** #2, #13; also #45, #46, #48, #54, #59, #60, #84, #87, #104, #105. A short `pread` before a media error is returned as EOF, skipping recovery. `O_APPEND` is passed to the backing descriptor, so mmap writeback appends. The daemon's umask and ownership are applied to new files, permissions are not enforced, and stored mtime is not updated by writes. **Status:** Fixed for #2 and #13. The rest open.

**I. Documentation that leads to data loss.** #18; also #49, #123. README's drive-removal steps invalidate parity unless the removed drive is the last `data` line. **Status:** #18 fixed in README and backed by a check at mount. #123 and #49 partly.

**J. Tests that cannot fail.** #77, #180, #181, #182, #203, #204, and the other test-gap entries under Low. The integration suite signals every `liveraid` process on the machine, and several checks pass on empty or failing output. **Status:** #131 and #136 fixed by new integration sections; #149, #177, #206 partly. The rest open.


## Open

### High

| # | Where | Kind | Issue |
|---|---|---|---|
| 34 (partly fixed) | `src/journal.c:597` | bug | With a hung drive fsync never returns, unmount reports success while the daemon lingers unsaved, and SIGTERM is ignored or kills it without saving |

### Medium

| # | Where | Kind | Issue |
|---|---|---|---|
| 41 | `src/fuse_ops.c:882` | bug | lr_create opens a stray real file unchecked: invisible names fail with EEXIST, or old contents come back with no parity |
| 42 (partly fixed) | `src/fuse_ops.c:1017` | oversight | lr_unlink ignores the result of unlink(2): rm succeeds while the real file stays |
| 43 | `src/fuse_ops.c:432` | bug | Directories and symlinks whose only backing directory was on a lost drive vanish, and rebuild does not restore them |
| 44 | `src/fuse_ops.c:100` | bug | Stale dir_table record after drive loss: parent cannot be removed, symlink creation gets EEXIST, mkdir adds a duplicate record |
| 45 | `src/fuse_ops.c:882` | bug | The daemon's umask is applied to every create and mkdir |
| 46 | `src/fuse_ops.c:910` | oversight | New files and directories are owned by the daemon, not by the caller |
| 47 | `src/fuse_ops.c:323` | bug | make_backing_dir drops setgid and ownership when it creates a directory on another drive |
| 48 | `src/fuse_ops.c:906` | bug | Stored file mtime is never updated by writes, so degraded getattr and rebuild use the creation time |
| 49 (partly fixed) | `src/fuse_ops.c:439` | doc-mismatch | Explicit directory mtime is frozen at mkdir; README says it is tracked |
| 50 | `src/fuse_ops.c:361` | bug | A missing drive directory is silently re-created and new files are stored in it |
| 51 | `src/fuse_ops.c:882` | incomplete-feature | No placement fallback: one unwritable or full selected drive fails every create and mkdir |
| 52 | `src/metadata.c:323` | bug | An empty file's stale start position raises the allocator high-water mark on load and leaks the positions below it |
| 53 | `src/fuse_ops.c:877` | bug | Paths are silently truncated to PATH_MAX: distinct long virtual paths share one real file and overwrite each other |
| 54 | `src/fuse_ops.c:709` | bug | O_DIRECT is passed to the backing file but reads use an unaligned buffer (EINVAL on filesystems that enforce alignment) |
| 55 | `src/fuse_ops.c:1395` | oversight | Every truncate rebuilds the drive's whole position index under the global write lock |
| 57 (partly fixed) | `src/fuse_ops.c:1098` | bug | Directory rename while a drive is missing strands that drive's files |
| 58 | `src/fuse_ops.c:1627` | bug | Failed chown/chmod on a directory is still recorded and reported |
| 59 | `src/fuse_ops.c:1333` | bug | ftruncate ignores the file handle and fails with EACCES on files with a read-only mode |
| 60 | `src/fuse_ops.c:2054` | oversight | No permission enforcement: default_permissions is not enabled and callbacks never check the caller |
| 61 | `src/journal.c:200` | bug | With parity_threads > 1 every open, create and write stalls for the whole parity drain (writer starvation on state_lock) |
| 62 | `src/fuse_ops.c:1689` | bug | Write racing with an O_TRUNC open records a size larger than the real file; parity stays stale |
| 64 | `src/main.c:226` | bug | main() rewrites the content file even when nothing was mounted (--help, failed mount), making loader-side drops permanent |
| 65 | `src/fuse_ops.c:1727` | oversight | A growing file that is not last on its drive is relocated and fully re-marked dirty on every growth step |
| 67 | `src/parity.c:169` | oversight | Parity files are never fsynced, yet the crash bitmap is cleared as soon as a drain has issued its writes |
| 68 | `src/journal.c:594` | bug | journal_flush waits for a globally empty bitmap, so fsync can block as long as anyone keeps writing |
| 69 | `src/config.c:108` | oversight | Relative paths are accepted, but the process changes directory to / before saving, so a relative content path is never written |
| 70 | `src/state.h:37` | oversight | Every file record embeds two PATH_MAX arrays: about 8.3 KiB of resident memory per file, and live rebuild allocates 4 KiB per file on top |
| 71 | `src/parity.c:92` | oversight | Parity files are created mode 0644 and expose file contents to any local user |
| 73 | `src/config.c:100` | oversight | Config paths are not cross-checked: two parity levels may share one file, and an empty content path passes validation |
| 75 | `src/config.c:85` | oversight | Duplicate drive names are accepted; after a remount the second drive's files are attributed to the first |
| 76 | `src/metadata.c:395` | bug | Drive names are written unescaped: a name containing `\|` makes every file on that drive vanish on remount |
| 77 | `tests/integration.sh:318` | test-gap | Integration suite signals and SIGKILLs every liveraid process on the machine |
| 78 | `src/rebuild.c:62` | bug | Files whose name exceeds 244 bytes can never be rebuilt (temporary-name suffix overflows NAME_MAX) |
| 80 (partly fixed) | `src/rebuild.c:327` | oversight | Offline rebuild trusts whatever metadata_load returns: missing content file means success, a CRC-failed copy is used although a good copy exists |
| 81 | `src/parity.c:213` | bug | With a non-root daemon, a file it cannot read (chmod 000) leaves its parity positions stale forever |
| 82 | `src/config.c:86` | oversight | Drive names are not validated: a `\|` in a name loses that drive's records, duplicate names are accepted |
| 83 | `src/fuse_ops.c:716` | oversight | RLIMIT_NOFILE is never raised although the daemon holds one descriptor per open handle; at the limit parity updates fail too |
| 84 | `src/fuse_ops.c:1384` | oversight | Holes are written out as zero blocks in every parity file; parity space follows apparent size and fsync waits for it |
| 85 | `src/fuse_ops.c:398` | incomplete-feature | Files already present on a data drive are invisible and there is no way to import them |
| 86 | `src/state.c:298` | oversight | A failed allocation in state_rebuild_pos_index leaves the drive with an empty position index |
| 87 | `src/fuse_ops.c:1343` | bug | Block count wraps at 2^32 blocks; a large sparse truncate silently drops parity coverage |
| 88 | `src/fuse_ops.c:2060` | oversight | If the journal cannot start, the filesystem still mounts read-write with no parity updates and no periodic saves |
| 89 | `src/parity.c:220` | bug | Parity covers bytes past a file's recorded size, which a rebuild does not restore |
| 90 | `src/journal.c:464` | oversight | Stale-parity and journal warnings go only to stderr, which a background mount discards |
| 91 (partly fixed) | `src/journal.c:39` | oversight | Allocation and thread-start failures drop dirty positions without a trace |
| 92 | `src/main.c:170` | oversight | Crash bitmap exists only beside the first content path, with no redundancy |
| 93 | `src/fuse_ops.c:882` | oversight | Content, bitmap and socket files kept inside a data directory can be opened and deleted through the mount |
| 94 | `src/fuse_ops.c:405` | oversight | Dead-drive getattr reports st_blocks 0, so sparse-aware tools archive the file as zeros |
| 95 | `src/fuse_ops.c:715` | bug | Replace-by-rename is not atomic for concurrent openers and readers: spurious ENOENT |
| 96 | `src/fuse_ops.c:195` | oversight | is_virtual_dir scans every file record for each getattr of a missing name or a directory |
| 97 | `src/fuse_ops.c:488` | oversight | lr_readdir is quadratic in directory size and holds the read lock throughout: a large ls stalls every open and write |
| 98 | `src/fuse_ops.c:500` | bug | lr_readdir dereferences a NULL from an unchecked strdup: the daemon segfaults on ls once memory runs out |
| 99 | `src/journal.c:302` | oversight | Periodic content save writes and fsyncs every content copy while holding state_lock: all writes stall for its duration |
| 100 | `src/fuse_ops.c:1670` | oversight | fsync, close and unmount all succeed while parity writes fail; a full parity volume gives no back-pressure |
| 101 | `src/journal.c:318` | bug | Stale positions are re-drained in full every 60 s with no backoff; fsync stalls behind each pass |
| 103 | `src/state.c:223` | incomplete-feature | lfs placement has no free-space floor: every create goes to a drive with a few KiB left |
| 104 | `src/fuse_ops.c:1353` | bug | Allocator failure after the real truncate or write succeeded leaves a size without positions; a remount turns it into overlapping ranges |
| 105 | `src/fuse_ops.c:1364` | bug | In-place file growth bumps next_free with no overflow check: the high-water mark wraps and positions are handed out twice |
| 106 | `src/fuse_ops.c:1531` | bug | Drive syscalls under the write lock: one metadata call on a hung drive's file freezes the whole mount, including stat and readdir |
| 107 | `src/fuse_ops.c:692` | bug | A hung drive stalls every open, write and close on the healthy drives (drive I/O done under the state read lock) |
| 108 | `src/fuse_ops.c:227` | oversight | Lookups of new names, directory stat/list/xattr and creates probe every drive, so work on healthy drives blocks on the hung one |
| 109 | `src/main.c:207` | oversight | Ten requests blocked on one drive exhaust libfuse's worker pool; nothing else is served |
| 110 | `src/fuse_ops.c:1302` | bug | rmdir removes the backing directories on healthy drives and then fails because a dead drive returned an error; the dir record stays |
| 111 | `src/state.c:214` | oversight | A data drive that is not mounted is accepted: new files go to the directory underneath (the root filesystem) and are hidden when the drive is mounted |
| 112 | `src/fuse_ops.c:729` | bug | A handle opened while its drive was missing keeps using parity recovery after the drive is back and returns EIO on intact data |
| 113 (partly fixed) | `src/ctrl.c:254` | oversight | Live rebuild cannot be cancelled: client disconnect is detected but ignored; a second client queues silently and repeats the whole rebuild |
| 114 | `src/ctrl.c:204` | oversight | Live rebuild uses the running daemon's drive directory, not the one in the config passed with -c, and reports success |
| 115 | `src/ctrl.c:103` | oversight | Rebuild writes the whole drive into a not-mounted drive's mountpoint; the copy left there is later served as the drive and corrupts parity |
| 116 | `src/parity.c:151` | oversight | Parity files carry no identity: swapped parity levels, or one file shared by two arrays, are accepted and recovery returns garbage |
| 117 | `src/state.c:25` | oversight | Data directories exchanged under unchanged drive names go unnoticed: the array runs fully degraded with no message and rebuild duplicates data onto the wrong disk |
| 118 | `src/main.c:207` | oversight | Mountpoint is not checked against the data directories: mounting over one deadlocks the daemon beyond SIGKILL |
| 119 (partly fixed) | `src/journal.c:301` | doc-mismatch | Periodic content and bitmap saves cannot fire while a drain batch runs, so the crash window is not bounded by bitmap_interval |
| 120 (partly fixed) | `src/journal.c:113` | oversight | An unclean shutdown is not detected: the next mount gives no warning and schedules no repair, and recovery then returns wrong data |
| 121 | `src/fuse_ops.c:1302` | bug | rmdir (and rm -r) while a drive is missing reports success; the directory returns with the drive and can then be undeletable |
| 122 | `src/state.c:253` | oversight | mostfree puts every concurrently created file on the same drive; writes then fail with ENOSPC while other drives are empty |
| 123 (partly fixed) | `README.md:142` | doc-mismatch | README's parity sizing rule is wrong: parity can need many times the largest data drive, and a full parity volume is silent |
| 124 | `src/fuse_ops.c:1302` | bug | A directory that holds an untracked real file cannot be removed: rmdir returns ENOTEMPTY while readdir shows it empty |

### Low

| # | Where | Kind | Issue |
|---|---|---|---|
| 125 | `src/fuse_ops.c:941` | oversight | Symlink names are not length-checked |
| 127 | `src/fuse_ops.c:39` | test-gap | The 'unlinked' record path is never exercised; the test named for it goes through a rename |
| 129 | `src/fuse_ops.c:1419` | oversight | statfs counts shared filesystems once per drive and reports zero inodes |
| 130 | `src/fuse_ops.c:1036` | oversight | RENAME_WHITEOUT is silently ignored |
| 132 | `src/config.c:190` | incomplete-feature | The `mountpoint` directive is required but never used |
| 133 | `src/main.c:25` | bug | SIGUSR handlers can write into freed memory during shutdown |
| 134 | `src/fuse_ops.c:1850` | oversight | Directory xattr operations fail outright if one backing drive lacks xattr support |
| 137 | `src/parity.c:468` | oversight | Repair never rewrites a parity block it cannot read |
| 139 | `src/config.c:116` | oversight | Block sizes of 2 GiB and above pass validation but cannot work |
| 142 | `tests/test_parity.c:169` | test-gap | Parity tests stop at 8 drives, 4 levels and two lost drives |
| 143 (partly fixed) | `src/journal.c:121` | oversight | Bitmap save failures are silent and the rename is not made durable |
| 144 | `src/journal.c:271` | oversight | Worker timers use the wall clock, so a backward clock step stalls drains and saves |
| 145 | `tests/test_journal.c:30` | test-gap | test_journal never drains with parity, so the stale set, bitmap round trip and marking rules are untested |
| 146 | `src/config.c:47` | oversight | A # anywhere in a config line truncates the value, and lines over 4095 bytes are split |
| 147 | `src/config.c:115` | oversight | Numeric directives accept trailing garbage; the multiple-of-64 check cannot fail and blocksize has no practical upper bound |
| 148 | `src/metadata.c:327` | oversight | The loader does not cross-check records: duplicate paths and free extents inside a file's range are accepted |
| 149 (partly fixed) | `tests/test_metadata.c:13` | test-gap | No test covers a corrupt or truncated content file or the free-space placement policies; unit tests share fixed /tmp names |
| 150 | `src/rebuild.c:114` | bug | setuid/setgid bits are lost on rebuilt files (chmod is applied before lchown) |
| 151 | `src/rebuild.c:64` | bug | A file with permission bits 000 is rebuilt as 0644 |
| 152 | `src/ctrl.c:110` | oversight | Temp name `<file>.lr-rebuild` collides with real files and leftovers are never cleaned up |
| 153 | `src/ctrl.c:254` | bug | File names are sent unescaped in the socket protocol; a newline in a name injects protocol lines |
| 154 | `src/rebuild.c:226` | bug | Stack buffer over-read in the rebuild client for a -d argument longer than 246 bytes |
| 155 | `src/ctrl.c:352` | oversight | Control thread exits for good on any accept() error other than EINTR; later clients hang forever |
| 156 | `src/ctrl.c:227` | oversight | Live rebuild snapshots every path into a PATH_MAX slot: about 4 KiB of resident memory per file on the drive |
| 157 | `src/rebuild.c:96` | oversight | Rebuild writes every block, so sparse files come back fully allocated |
| 159 | `src/rebuild.c:41` | oversight | Rebuild creates a missing drive directory instead of refusing |
| 160 | `src/ctrl.c:392` | oversight | Control socket permissions are left to the umask; no peer check |
| 161 | `Makefile:44` | test-gap | No unit tests for rebuild.c or ctrl.c; integration tests cover only the successful path |
| 162 | `src/journal.c:477` | bug | ThreadSanitizer: scrub/repair flags and control-server fields are accessed without synchronisation |
| 164 | `tests/integration.sh:438` | test-gap | No test exercises scrub, repair, rebuild or degraded reads while files are being written |
| 165 | `src/fuse_ops.c:771` | oversight | Transparent recovery is attempted only for ENOENT/EIO/ENXIO on open and EIO on read |
| 166 | `src/fuse_ops.c:1644` | oversight | Deferred write errors are never reported at close: flush is a no-op and release ignores close() |
| 167 | `Makefile:24` | bug | Makefile does not regenerate the version when the commit count changes |
| 168 | `Makefile:47` | oversight | Test binaries have no header dependencies, so `make test` can run stale tests; no install target |
| 169 | `src/state.h:29` | incomplete-feature | Fields, functions and checks that are written or declared but never used |
| 171 | `src/parity.c:472` | incomplete-feature | No data checksums: scrub cannot tell corrupt data from stale parity, and repair makes parity match whatever the data is |
| 172 | `AGENTS.md:46` | test-gap | Tests leave the paths behind these findings unexercised; three modules have no unit tests |
| 173 | `src/metadata.c:147` | oversight | Free-extent and next_free header lines are applied without validation, so positions can be handed out twice |
| 174 | `tests/integration.sh:310` | test-gap | Integration sections depend on sub-second timing against the worker's timers |
| 175 | `src/ctrl.c:419` | bug | ctrl_stop changes running and sock_fd while the control thread reads them (TSan) |
| 176 | `src/fuse_ops.c:2054` | oversight | Inode numbers are assigned by lookup order and change across remounts |
| 177 (partly fixed) | `tests/integration.sh:318` | test-gap | No test covers the namespace after a crash, damaged content files or failed saves; the integration script kills every liveraid daemon |
| 178 | `src/main.c:65` | bug | `kill -USR1 $(pidof liveraid)` kills a running `liveraid rebuild` and signals every array on the machine |
| 179 | `src/main.c:102` | incomplete-feature | Cannot be mounted from /etc/fstab (mount.fuse3 passes no -c); README says nothing about boot, service units or restart after a crash |
| 180 | `tests/integration.sh:88` | test-gap | check_clean_parity passes a repair line that reports 10 mismatches |
| 181 | `tests/integration.sh:131` | test-gap | Eleven parity-clean checks pass when zero positions were checked |
| 182 | `tests/integration.sh:339` | test-gap | Crash-recovery section passes without the bitmap being used |
| 183 | `tests/integration.sh:54` | oversight | A failing command aborts the suite with no FAIL line, no summary, mount left behind |
| 184 | `src/fuse_ops.c:68` | test-gap | Dropping the dirty mark on delete or shrinking truncate passes every test |
| 185 | `src/parity.c:70` | test-gap | No test pins the parity coefficients; changing one passes everything |
| 186 | `src/ctrl.c:248` | test-gap | Two rebuild fixes from 8ec1460 can be reverted with all tests green |
| 187 | `src/alloc.c:60` | oversight | free_positions scans the extent list from the start, so loading the content file is quadratic in the number of free extents |
| 188 | `src/fuse_ops.c:89` | oversight | rmdir walks all three record lists under the write lock; mkdir pays two full scans |
| 189 | `src/fuse_ops.c:1109` | oversight | Directory rename walks and re-hashes every file, directory and symlink record under the write lock |
| 190 | `src/metadata.c:334` | oversight | Content load rebuilds the position index once per drive, each time walking the whole file list |
| 191 | `tests/integration.sh:120` | test-gap | No test holds more than 20 files or injects an allocation failure, so the scaling and out-of-memory paths are unexercised |
| 192 | `src/fuse_ops.c:328` | oversight | Errors creating backing directories are discarded; create, mkdir and rename then report ENOENT |
| 193 | `src/fuse_ops.c:1216` | oversight | Rename over a file on another drive ignores the failed unlink of the replaced file (separate sites from lr_unlink) |
| 194 | `src/fuse_ops.c:624` | oversight | readdir silently omits entries when a backing directory cannot be opened |
| 196 | `tests/test_parity.c:234` | test-gap | No test makes a write or a parity read fail: the stale path is only reached through a missing data file |
| 197 | `src/fuse_ops.c:1821` | oversight | getxattr and listxattr on a vanished drive's files return ENOTCONN: backing_unavailable has the same short errno list |
| 198 | `tests/integration.sh:1552` | test-gap | Tests simulate drive failure only by moving one real file away; no test covers a drive that hangs or disappears under open handles |
| 199 | `src/ctrl.c:328` | incomplete-feature | Control protocol has no status query: drain backlog, stale positions and scrub progress cannot be read on a background mount |
| 200 (partly fixed) | `src/metadata.c:160` | oversight | Content file `# version:` and magic line are written but never read; a foreign or newer-format file is loaded and rewritten as version 1 |
| 201 | `src/fuse_ops.c:1594` | test-gap | Five fixes from 3020760 and ea843b6 are not held by any test |
| 202 | `src/ctrl.c:171` | test-gap | Rebuild's restore of mode and mtime, and stored owner and mtime, are unchecked |
| 203 | `tests/integration.sh:419` | test-gap | Remount-persistence checks for directories, chown and setuid cannot fail |
| 204 | `tests/integration.sh:925` | test-gap | Section 18 rebuild checks pass when the rebuild fails; sections 4-5 pass on empty lists |
| 205 | `tests/integration.sh:739` | test-gap | Symlink xattr checks never reach liveraid's symlink branches |
| 206 (partly fixed) | `tests/integration.sh:103` | oversight | unmount_fs gives the daemon 0.3 s to finish; mount check matches any 'lrt' |
| 207 | `tests/test_hash.c:126` | test-gap | Hash 'stability' test compares the function with itself; config error paths untested |
| 208 | `tests/integration.sh:690` | doc-mismatch | Skipped xattr checks are counted as five passes; section labels disagree |
| 209 (partly fixed) | `src/fuse_ops.c:420` | oversight | Explicit directories and symlinks report atime/ctime 0 and a fixed link count; README says ctime is tracked |
| 210 | `src/metadata.c:392` | oversight | .fuse_hidden files are ordinary records: a crash leaves deleted files behind for good, and rm -rf fails while a file is open |
| 211 | `src/metadata.c:300` | oversight | Loader accepts virtual paths with `..` components or no leading slash: rebuild writes outside the drive directory |
| 214 | `src/journal.c:170` | oversight | The bitmap file is trusted without a checksum or bound: bits above every drive's high-water mark are drained as zero blocks into the parity files |
| 215 | `src/config.c:100` | oversight | A repeated `parity N` line silently replaces the earlier one; drive names are cut to 63 bytes without a message |
| 216 | `tests/test_alloc.c:164` | test-gap | No fuzz, property or boundary tests for the loaders, the control protocol or position arithmetic near 2^32 |

## Partly fixed

These are still open. The note says what was done and what remains.

| # | Severity | Issue | Done, and what remains |
|---|---|---|---|
| 34 | high | With a hung drive fsync never returns, unmount reports success while the daemon lingers unsaved, and SIGTERM is ignored or kills it without saving | The content file and bitmap are now saved before the final drain, and signals no longer kill the daemon mid-save. `fsync` and the final drain still wait without limit on a drive that hangs. |
| 42 | medium | lr_unlink ignores the result of unlink(2): rm succeeds while the real file stays | A failed real `unlink` is now reported on stderr. `rm` still succeeds and the record is dropped. |
| 49 | medium | Explicit directory mtime is frozen at mkdir; README says it is tracked | README and INTERNALS now describe the behaviour. The stored mtime is still not updated when entries change. |
| 57 | medium | Directory rename while a drive is missing strands that drive's files | Documented in README Limitations; behaviour unchanged. |
| 80 | medium | Offline rebuild trusts whatever metadata_load returns: missing content file means success, a CRC-failed copy is used although a good copy exists | A damaged copy is no longer used when a good one exists. With no content file at all, rebuild still reports nothing to do. |
| 91 | medium | Allocation and thread-start failures drop dirty positions without a trace | A batch that cannot be drained for lack of scratch memory is kept as stale instead of dropped. Other allocation failures not revisited. |
| 113 | medium | Live rebuild cannot be cancelled: client disconnect is detected but ignored; a second client queues silently and repeats the whole rebuild | A client that disconnects, and an unmount, now cancel the rebuild. A second client still queues behind the first. |
| 119 | medium | Periodic content and bitmap saves cannot fire while a drain batch runs, so the crash window is not bounded by bitmap_interval | Documented (README, INTERNALS); scrubs no longer run on the worker. A long drain still delays the periodic save. |
| 120 | medium | An unclean shutdown is not detected: the next mount gives no warning and schedules no repair, and recovery then returns wrong data | An unclean shutdown is now detected (the intent log is present) and reported, and namespace changes are replayed. No repair is scheduled automatically for blocks overwritten in place. |
| 123 | medium | README's parity sizing rule is wrong: parity can need many times the largest data drive, and a full parity volume is silent | README corrected. A parity write failure is logged with its reason and a failing level is taken out of use, but only on stderr, which a background mount discards. |
| 143 | low | Bitmap save failures are silent and the rename is not made durable | Write errors are checked and propagated and the file is synced before the rename. The directory is not synced after the rename. |
| 149 | low | No test covers a corrupt or truncated content file or the free-space placement policies; unit tests share fixed /tmp names | Unit and integration tests now cover damaged, stale and unreadable content files. Placement policies and shared `/tmp` names unchanged. |
| 177 | low | No test covers the namespace after a crash, damaged content files or failed saves; the integration script kills every liveraid daemon | Integration tests 38 and 41 added. The script still finds daemons with `pidof liveraid`. |
| 200 | low | Content file `# version:` and magic line are written but never read; a foreign or newer-format file is loaded and rewritten as version 1 | A newer `# version:` is refused. The magic line and the bitmap header are still not checked. |
| 206 | low | unmount_fs gives the daemon 0.3 s to finish; mount check matches any 'lrt' | `unmount_fs` waits for the daemon to exit. The mount check still matches any `lrt`. |
| 209 | low | Explicit directories and symlinks report atime/ctime 0 and a fixed link count; README says ctime is tracked | README corrected to say only mtime is stored. atime/ctime are still zero. |

## Fixed

| # | Severity | Issue | How |
|---|---|---|---|
| 1 | critical | Shrinking truncate that ends inside a block leaves parity stale (silent wrong recovery) | `lr_truncate` marks the new last block dirty when a shrink ends inside it. Integration test 32. |
| 2 | high | lr_read skips parity recovery when readable bytes precede a media error (short pread returned as EOF) | `lr_read` loops on `pread` and completes from parity any range the file cannot supply before its recorded size; a short count is never returned as end of file. Integration test 42 covers a file that ends early; a mid-file read error cannot be injected without root and has no test. |
| 3 | high | Live rebuild replaces a file that is opened and written after its one-time open_count check | Live rebuild reconstructs under `write_lock` and, before the rename, re-checks under the state write lock that the record is the same, closed and unchanged (`change_seq`, size, positions); otherwise `skip PATH busy`. |
| 4 | high | Namespace changes are neither persisted nor reconciled: after a daemon crash fsynced new files vanish and deleted files return as zeros | Intent log (`src/intent.c`): every namespace change is appended to `<content>.log` and replayed at the next mount after an unclean shutdown; `fsync` syncs the log. Integration test 41, `tests/test_intent.c`. |
| 5 | high | Directory rename into another parent fails with ENOENT and can be left half applied | Directory branch of `lr_rename` rewritten: creates the destination's parents on each drive, rolls back drives already renamed on failure, re-keys with `state_rename_tree`. Integration test 40. |
| 6 | high | Directory rename onto a non-empty directory half-renames or merges | Same rewrite: a non-empty destination gives `ENOTEMPTY`, a file or symlink `ENOTDIR`, an empty directory is replaced and its record dropped. Integration test 40. |
| 7 | high | Unmount followed at once by a new mount silently loses the last session's metadata | Instance lock (`src/lock.c`) held from before the content file is read until exit; a new mount waits for a daemon that is stopping. Integration test 35. |
| 8 | high | Daemon is killed by SIGPIPE during teardown when a control-socket client has gone away | SIGPIPE ignored; control replies use `send(MSG_NOSIGNAL)`. Integration test 36. |
| 9 | high | Mount proceeds without parity when a parity file cannot be opened, and discards all dirty positions | A parity level that cannot be opened is left closed and recorded as out of use; the mount continues with the others and dirty positions are kept. Integration test 39. |
| 10 | high | A missing parity file is silently recreated empty; recovery then returns garbage as valid data | `parity_open` does not create the file of a level the array already had; an empty file under an array with data is rewritten in full before use. Integration test 39. |
| 11 | high | Signal-triggered scrub/repair runs inside the journal worker: fsync, parity updates and periodic saves stop until it ends | A scrub or repair requested by signal runs on its own thread; the worker keeps draining and saving. |
| 12 | high | Control socket failure is only a warning; `liveraid rebuild` then runs offline against the live mount and overwrites healthy files | Offline rebuild takes the instance lock and refuses when a daemon holds it. Integration test 35. |
| 13 | high | O_APPEND is passed to the backing fd, so mmap writeback through such a handle appends instead of writing in place | `O_APPEND` is masked from every backing open. Integration test 33. |
| 14 | high | The blocksize stored in the content file is never compared with the config; a changed blocksize silently remaps every file | `# blocksize:` is compared with the config at load; a mismatch refuses the mount. Integration test 38. |
| 15 | high | A failed save of one content path goes unreported, and the stale first copy then wins on the next mount | `metadata_save` checks every step and reports paths it could not write; each save carries a generation and the newest valid copy is loaded. Integration test 38. |
| 16 | high | Recovery decodes with data that changed after the stale check (writes land before they are marked dirty) | Writes hold `write_lock` shared from before `pwrite` until the dirty mark; recovery and live rebuild take it exclusively. |
| 17 | high | Recovery always uses the lowest parity levels; an unreadable level is never replaced by a higher one | `parity_recover_block` uses any sufficient set of levels that are in use, current and readable at the position. `tests/test_parity.c`. |
| 18 | high | README's drive-removal procedure invalidates all parity unless the removed drive is the last data line | README rewritten: only the last `data` line can be removed without a full parity rewrite, and rebuild restores onto the same drive only. The content file records drive order; a change takes all parity out of use until it has been rewritten. Integration test 39. |
| 19 | high | Socket 'scrub repair' runs on the control thread and races the journal drain, leaving parity permanently stale | Scrub holds `parity_lock` exclusively per position against the drain, and leaves positions waiting in the journal to it. |
| 20 | high | Saved bitmap with a position >= 67,108,864 is silently discarded on load | Bitmap load accepts any size consistent with the file; an unusable bitmap file takes every level out of use and all parity is rewritten. Integration test 39. |
| 21 | high | Content save ignores flush/fsync/close errors and renames a truncated temp file over the good content file | The content file is built in memory and each write, `fsync`, `close` and `rename` is checked; a failed temp file is removed and never renamed. |
| 22 | high | A truncated or corrupt first content file is loaded, never falls back to the second copy, and is then saved over every good copy | A copy without a matching CRC footer is never loaded; the newest valid copy is. Integration test 38. |
| 23 | high | A content file that cannot be opened for any reason is treated as a fresh array and then overwritten with empty state | Only "no file at any path" is a new array; a content file that exists but cannot be used refuses the mount, as does a missing content file beside non-empty parity. Integration test 38. |
| 24 | high | Unmount waits for the running control command; daemon lingers with unsaved metadata and a remount yields two daemons on one array | Shutdown saves first, then shuts down the control connection and tells a running command to stop. Integration test 36. |
| 25 | high | After a crash a file that grew keeps its old recorded size: repair reports clean, rebuild silently truncates it | Intent log records size and position changes; at recovery each record's size is reconciled with the real file. Integration test 41. |
| 26 | high | After a crash, a deleted file reappears and reads return zeros or another file's data | Unlinks are logged and replayed; freed positions are marked dirty at recovery. Integration test 41. |
| 27 | high | Redundant content paths: the first file found always wins, even when stale or CRC-bad, and the newer or intact copy is then overwritten | See #15 and #22: the highest-generation valid copy is loaded, and stale or damaged copies are replaced by the next save. Integration test 38. |
| 28 | high | Rebuild overwrites files that are present and intact with a reconstruction from stale metadata | Rebuild skips files that are present unless `-o` (`rebuild-overwrite` on the socket) is given. Integration tests 31 and 41. |
| 29 | high | A control-socket client connected at unmount blocks shutdown, and its disconnect kills the daemon with SIGPIPE before metadata is saved | See #8 and #24. |
| 30 | high | Stale records left by a crash cause permanent scrub read errors that repair cannot fix and block recovery of other drives | With the intent log there are no ghost records after a crash; allocators are rebuilt from the file records at recovery. |
| 31 | high | A failed metadata_load is only a warning: the half-loaded file table is kept and written back over the content file | A failed `metadata_load` is fatal. |
| 32 | high | One failing parity level marks every updated position stale, so the healthy levels are refused for recovery | A parity write failure makes only that level stale at that position; other levels stay usable. A level with more than 1024 failures is taken out of use. `tests/test_parity.c`. |
| 33 | high | A short parity read is zero-filled and used: recovery returns garbage as good data | `parity_read_block` reports a short read; such a level is not used at that position and scrub counts it as a mismatch. |
| 35 | high | A signal after the FUSE loop exits kills the daemon before its only metadata save (systemd ExecStop=fusermount3 -u, or Ctrl-C twice) | liveraid installs its own SIGTERM/SIGINT/SIGHUP handlers, which are ignored once shutdown has begun. Integration test 37. |
| 36 | high | Final flush is unbounded and precedes the only save: a stop timeout turns an orderly shutdown into a crash | The checkpoint (bitmap, content file) is taken before the final flush. |
| 37 | high | README's offline-rebuild recipe (fusermount3 -u, then liveraid rebuild) races the exiting daemon and writes garbage reported as OK | See #12: an offline rebuild started while the old daemon is stopping waits for it. |
| 38 | high | Nothing ties a parity file to the content file's generation: a parity file that missed a session is used as current | `# parity_levels:` and `# parity_valid:` in the content file record which levels are in use; a level that was away is recorded as out of use before serving and rewritten in full when it returns. Integration test 39. |
| 39 | high | Renaming a drive drops its files for good, and parity that still contains them makes other drives recover wrong data | A file record that names a drive not in the config refuses the mount. Integration test 38. |
| 40 | high | fsync on a directory is a silent no-op: after a crash an atomically saved document reads back as garbage | `fsyncdir` implemented: syncs the backing directories and the intent log. Integration tests 34 and 41. |
| 56 | medium | Renaming a directory over an empty directory leaves a ghost dir record that blocks rmdir of the parent | The destination's directory record is dropped when a directory is renamed over an empty one. |
| 63 | medium | No single-instance guard: a second invocation removes the running daemon's control socket and can serve the same array concurrently | See #7: the lock is taken before the control socket is touched. |
| 66 | medium | Teardown waits indefinitely on the control thread before the final flush and save | See #24. |
| 72 | medium | Control-socket scrub reports not-yet-drained positions as parity mismatches | A scrub mismatch at a position the journal still has is counted as pending, not as a mismatch, and is not rewritten by repair. |
| 74 | medium | A damaged bitmap file is ignored without a message and then deleted | An unusable bitmap file is reported and leads to a full parity rewrite. |
| 79 | medium | Rebuild client exits 0 when the connection drops before the `done` line | The rebuild client treats a reply that ends without `done` or `error` as a failure. |
| 102 | medium | Repair does not report failed parity writes, and scrub/repair are not connected to the journal's stale set | Repair counts a failed parity write as an error; scrub consults the journal's stale set. |
| 126 | low | FIFOs, sockets and device nodes cannot be created, and README does not list this | README lists it under Limitations. |
| 128 | low | An open file on a missing drive cannot be unlinked, and renaming such a file fails; neither is documented | README and INTERNALS list rename, utimens, xattr changes and unlink-while-open for a file on a missing drive. |
| 131 | low | Integration suite does not cover in-block shrinking truncate or directory renames into another parent or onto an existing directory | Integration tests 32 and 40. |
| 135 | low | README tells users to watch stderr for a `repair: ... fixed=...` line that is never printed in that form | README no longer asks for a manual repair after adding a level; the resync logs its own completion line. |
| 136 | low | Integration suite does not exercise the shutdown, restart and startup-fallback paths that fail | Integration tests 35 to 38. |
| 138 | low | A scrub that could not allocate its buffers is reported as a clean scrub of 0 positions | `parity_scrub` returns -1 when it cannot allocate and both callers report it. |
| 140 | low | AGENTS.md says parity_update_position takes the read lock; it relies on the caller | AGENTS.md, `parity.h` and `config.h` corrected. |
| 141 | low | README tells users to rebuild a dead drive's files "onto remaining drives", which rebuild cannot do | README corrected. |
| 158 | low | Rebuilt files are renamed into place without fsync and with close() unchecked; short-write messages print a stale errno | Both rebuild paths `fsync` the temp file and check `close` before renaming. |
| 163 | low | Docs describe locking for scrub and live rebuild that the code does not do | The code now takes the locks (see #3, #19) and INTERNALS has a Locks section that describes them. |
| 170 | low | Limitations omit several unsupported operations: utimens and rename on a missing-drive file, FIFOs and device nodes | README Limitations extended. |
| 195 | low | README sizes the parity volume by capacity only; a parity file past the filesystem's file-size limit fails silently | README states the file-size limit; a failed parity write is logged with its `errno`. |
| 212 | low | ctrl_send cuts long lines at 4095 bytes without a newline; the rebuild client then misses `done` and exits 0 for a failed file | A long reply line keeps its newline, and the client fails without a `done` line. |
| 213 | low | One idle control-socket connection blocks every later control command | A connection that sends nothing is dropped after 10 s. |
