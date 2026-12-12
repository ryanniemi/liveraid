#!/bin/bash
# Integration test suite for liveraid.
#
# Prerequisites:
#   - liveraid binary built:  make
#   - fusermount3 available:  apt install fuse3
#   - /tmp with ~500 MiB free
#
# Usage (from repo root):
#   bash tests/integration.sh
#
# Tests cover:
#   1. parity_threads=4 parallel drain + scrub (0 mismatches)
#   2. rmdir (empty and non-empty)
#   3. rename across directories + remount persistence
#   4. 2 parity levels, simultaneous 2-drive failure transparent recovery
#   5. Offline rebuild of 2 drives from 2-level parity
#   6. Live rebuild (socket) with busy-file skip + subsequent rebuild after close
#   7. Crash recovery: bitmap_interval 3, bitmap saved before drain + persists after kill -9
#   8. Multiple content paths: both written on save, secondary used when primary missing
#   9. Empty files: size=0 created and survives remount
#  10. Directory metadata: chmod and utimens persist across remount
#  11. Control socket: scrub and scrub repair return 0 mismatches
#  12. Position reuse: parity position freed by unlink is reused by next alloc
#  13. chown: uid/gid on files and dirs, immediate + remount persistence
#  14. Symlinks: create, readlink, getattr S_IFLNK, times, readdir, persistence, unlink
#  15. xattr: setxattr/getxattr/listxattr/removexattr on files, dirs, and symlinks
#  16. Placement policies: mostfree, lfs, pfrd smoke test (8 files + parity clean)
#  17. Relocating growth: parity at a file's old positions is recomputed when it moves
#  18. Open handle across rename: writes follow the renamed file, not its old name
#  19. Special characters in names: '|', newline and backslash survive a remount
#  20. Rename over an existing entry: no orphaned real file, parity still tracks
#      the renamed file, symlink-over-file and file-over-symlink
#  21. rmdir refuses directories holding only symlinks or files on a missing drive
#  22. utimens on symlinks: explicit time, "now", and mtime left unchanged
#  23. xattr on directories backed by several drives, on symlinks, and on a
#      file whose drive is missing
#  24. setuid/setgid cleared by write, truncate and O_TRUNC; content file agrees
#  25. Open with O_TRUNC on an existing file: size and parity follow
#  26. Writes do not each trigger a security.capability getxattr
#  27. Background mount (no -f): parity drains, fsync returns, control socket
#      answers, clean shutdown
#  28. Parallel drain with every count of dirty positions from 1 to 12
#  29. A zero-length file whose old start lies inside another file's positions
#  30. Adding a data drive keeps existing parity valid
#  31. Parity is not rewritten while a drive's data is unreadable: stale
#      positions are reported, refused by reads and rebuilds, saved at
#      unmount and brought up to date when the data returns
#  32. Shrinking truncate that ends inside a block keeps parity right
#  33. O_APPEND handles: page writeback lands in place
#  34. fsync on a directory
#  35. One process per array: second mount refused, offline rebuild refused
#      under a live mount, immediate remount waits for the old daemon
#  36. Control socket clients that hang up or idle cannot kill or stall the
#      daemon
#  37. SIGTERM shuts down cleanly; a signal after unmount loses nothing
#  38. Content file: truncated, stale, unreadable and missing copies; changed
#      blocksize; renamed drive
#  39. Parity levels: missing file not recreated, a level that missed a
#      session rewritten before use, empty replacement, added level, unusable
#      bitmap file, changed drive order
#  40. Directory rename: into another parent, onto non-empty/empty
#      directories and files
#  41. Crash (kill -9): creates, deletes, growth, renames and symlinks made
#      since the last save survive; parity follows
#  42. A real file that has lost its tail is read in full, the missing part
#      from parity
#  43. Identity: drive markers, parity headers, mountpoint and modes
#  44. Namespace: files already on a drive and strays are adopted (at a new
#      drive, after a crash, at create, at rmdir, by the import command);
#      liveraid's own names are refused; modes; directory times; O_DIRECT;
#      nothing on a missing drive changes; record-only directories survive
#      and are rebuilt
#  45. Positions: a file grows in place into free positions; sizes past
#      2^32 blocks are refused with EFBIG; parity for holes is a hole
#  46. Journal: an in-place write just before a crash is found in the intent
#      log and its parity recomputed; the status command; the exit status
#      after a clean unmount and after one that leaves parity stale
#  47. Rebuild: status during a rebuild and a second long command refused; a
#      client that goes away stops its rebuild; a config with the drive
#      elsewhere is refused; 250-byte names; no content file
#  48. A drive that hangs (a FIFO in place of a real file): create, write,
#      rename, stat and readdir go on while the drain waits on it
#  49. drive_timeout: a call that hangs under the file table lock gives up
#      after the limit and the drive is treated as missing (reads through
#      parity, new files elsewhere) until the call finishes; fsync and
#      unmount finish while the drain waits on a hung drive (exit status 2)
#  50. statfs: drives that share a filesystem count it once; inodes reported
#  51. Deletes and shrinks keep parity; rebuild restores mode and mtime, and
#      flushes first; a new backing directory takes the directory's mode;
#      chown drops setuid in the record; system.* xattrs on a symlink
#  52. Under load: scrub, repair, a degraded read and a live rebuild while
#      three writers churn files; their files intact and parity clean after;
#      unmount during a scrub stops it, tells the client and exits
#  53. utimens with UTIME_NOW/UTIME_OMIT on a directory without backing
#      directories; a drive whose backing directory refuses a new file
#  54. A data drive on a FUSE mount (a second liveraid): stopped, every call
#      into it hangs and stat, listing, statfs, fsync, xattrs and new files
#      wait drive_timeout at most; it answers again and is taken back;
#      killed (every call fails) and then an empty mountpoint, its files
#      are read through parity; unmount is quick
#  55. Scale: 100,000 files in one directory (records added to the content
#      file): mount, listing, stat, create, rename, delete and unmount stay
#      within bounds; memory per file reported
#  56. Writes that fail (a file size limit on a FUSE drive's daemon, EFBIG):
#      a parity level whose writes keep failing is parked and the other
#      recovers; a data write across the limit is cut short and one past it
#      fails, parity clean; once the limit is lifted the write works, and the
#      next mount rewrites the parked level
#  57. Inode numbers: unique, the same from stat and readdir, kept through
#      renames, a remount and a crash; an imported tree's directories have
#      numbers of their own, a directory only a drive holds one from its path
#  58. Replace by rename while others open, read and write the name: no
#      failure but a rare ESTALE, reads see one whole version, writes land in
#      the file the name gives (parity clean)
#  59. Directories removed or moved while a drive is missing: what the drive
#      held of them goes when it is back (at mount, and after a crash from
#      the intent log), unless the path is wanted again or holds files the
#      array does not know of
#  60. Block checksums: a damaged block named by a scrub and restored by a
#      repair, restored by the drain when met beside a change, a read
#      through parity from a damaged block failing, and blocks taken as
#      written after the machine went down until a repair
#
# Tests 1-9 use 4 drives + 2 parity levels + parity_threads=4.
# Tests 10-60 use various configs as noted inline.
# Drives and parity are created under /tmp/lrt/ and wiped before each test.

set -euo pipefail

MNT=/tmp/lrt/mount
CONF=/tmp/lrt/liveraid.conf
# Resolve the binary relative to the repo root (script lives in tests/)
REPO=$(cd "$(dirname "$0")/.." && pwd)
BIN=${LIVERAID_BIN:-$REPO/liveraid}     # another build: LIVERAID_BIN=/path
PASS=0; FAIL=0; SKIP=0

# A command that fails outside a check ends the run (set -e): say where, and
# still stop the daemons, unmount and print the summary.
SUMMARY_DONE=0
on_err() { echo "  FAIL  run aborted at line $1: $2"; FAIL=$((FAIL+1)); }
on_exit() {
    [ "$SUMMARY_DONE" = 1 ] && return
    inner_stop                          # section 54's drive, if it is up
    fusermount3 -u $MNT 2>/dev/null || true
    for p in $(lr_pids); do kill "$p" 2>/dev/null || true; done
    echo ""
    echo "========================================"
    echo "  $PASS passed,  $FAIL failed,  $SKIP skipped  (run aborted)"
    echo "========================================"
}
# Section 54's second liveraid (a FUSE data drive): resumed if stopped,
# killed, and its mountpoint let go.  Harmless when it is not running.
inner_pid=""
inner_stop() {
    if [ -n "$inner_pid" ]; then
        kill -CONT "$inner_pid" 2>/dev/null || true
        kill -9 "$inner_pid" 2>/dev/null || true
        wait "$inner_pid" 2>/dev/null || true
        inner_pid=""
    fi
    fusermount3 -u -z /tmp/lrt/inner/mnt 2>/dev/null || true
}
trap 'on_err $LINENO "$BASH_COMMAND"' ERR
trap on_exit EXIT

# Fixture: drive, parity, content and mount directories plus the main config.
mkdir -p /tmp/lrt/d1 /tmp/lrt/d2 /tmp/lrt/d3 /tmp/lrt/d4 \
         /tmp/lrt/parity1 /tmp/lrt/parity2 /tmp/lrt/content $MNT
cat > $CONF << 'CONFEOF'
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
data d3 /tmp/lrt/d3
data d4 /tmp/lrt/d4
parity 1 /tmp/lrt/parity1/liveraid.parity
parity 2 /tmp/lrt/parity2/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
parity_threads 4
CONFEOF

pass() { echo "  PASS  $1"; PASS=$((PASS+1)); }
fail() { echo "  FAIL  $1: ${2:-}"; FAIL=$((FAIL+1)); }
skip() { echo "  SKIP  $1"; SKIP=$((SKIP+1)); }

# Is this suite's filesystem mounted at $MNT (not just anything under
# /tmp/lrt)?
is_mounted() { grep -q " $MNT fuse" /proc/mounts; }

# The daemons this suite started: its own binary with a config under
# /tmp/lrt, one PID per line.  Never `pidof liveraid` or `pkill liveraid`:
# they would signal (or kill) any other array running on the machine.
lr_pids() { pgrep -f -- "^$BIN (-c )?/tmp/lrt/" || true; }

# fsync a file through the mount: lr_fsync drains all dirty parity before
# returning, so no drain-timer sleep is needed.
flush_parity() {
    python3 -c "
import os, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
os.fsync(fd)
os.close(fd)
" "$1"
}

# Send signal $1 (USR1 scrub, USR2 repair) to the daemon and wait, up to
# 15 s, for one more log line matching $2: its result.  The daemon's signal
# thread wakes the worker at once; the wait bounds a slow machine.
signal_and_wait() {
    local before; before=$(grep -cP "$2" /tmp/lrt/liveraid.log || true)
    kill -"$1" $(lr_pids) 2>/dev/null || true
    for _ in $(seq 1 150); do
        [ "$(grep -cP "$2" /tmp/lrt/liveraid.log || true)" -gt "$before" ] && return 0
        sleep 0.1
    done
    return 1
}

# Is a repair result line from the log (signal format) clean: positions
# were checked, and none mismatched, was fixed or failed to read?
check_clean_parity() {
    echo "$1" | grep -qP "^repair: [1-9]\d* positions checked, 0 mismatches, 0 fixed, 0 read errors$"
}

mount_fs() {
    $BIN -c $CONF -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
    sleep 1.5
    if ! is_mounted; then
        echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
    fi
}

# Unmount and wait for the daemon to finish: fusermount3 returns as soon as
# the filesystem is detached, while the daemon still has parity to drain and
# the content file to save.
unmount_fs() {
    fusermount3 -u $MNT 2>/dev/null || true
    for _ in $(seq 1 100); do
        [ -n "$(lr_pids)" ] || break
        sleep 0.1
    done
    sleep 0.1
}

wipe_data() {
    unmount_fs
    rm -rf /tmp/lrt/d1/* /tmp/lrt/d2/* /tmp/lrt/d3/* /tmp/lrt/d4/* \
            /tmp/lrt/d[1-4]/.liveraid-drive /tmp/lrt/d[1-4]/.lr-rebuild.* \
            /tmp/lrt/parity1/* /tmp/lrt/parity2/* /tmp/lrt/content/* 2>/dev/null || true
    > /tmp/lrt/liveraid.log
}

# The bitmap file is kept at every save; with nothing out of date it is just
# its 40-byte header (magic, word count, array ID) and 4-byte checksum.
bitmap_clean() { [ "$(stat -c %s "$1" 2>/dev/null)" = "44" ]; }
bitmap_dirty() { [ "$(stat -c %s "$1" 2>/dev/null || echo 0)" -gt 44 ]; }

# Parity files start with a 4096-byte header.
PHDR=4096

# ===================================================================
echo ""
echo "=== parity_threads=4: parallel drain + scrub ==="
wipe_data
mount_fs

for i in $(seq 1 20); do
    dd if=/dev/urandom of=$MNT/file${i}.bin bs=65536 count=3 2>/dev/null
done
flush_parity $MNT/file1.bin

signal_and_wait USR2 '^repair: \d+ positions checked' || true
unmount_fs

result=$(grep "repair:" /tmp/lrt/liveraid.log | tail -1 || true)
echo "  $result"
if [ -n "$result" ] && check_clean_parity "$result"; then
    pass "parity_threads=4: 20 files, parallel drain, 0 mismatches"
else
    fail "parity_threads=4" "$result"
fi

# ===================================================================
echo ""
echo "=== rmdir ==="
wipe_data
mount_fs

mkdir $MNT/toremove
[ -d $MNT/toremove ] && pass "rmdir: mkdir succeeds" || fail "rmdir" "mkdir failed"
rmdir $MNT/toremove
[ ! -e $MNT/toremove ] && pass "rmdir: dir removed" || fail "rmdir" "dir still present"

mkdir $MNT/nonempty
echo "x" > $MNT/nonempty/file.txt
rmdir $MNT/nonempty 2>/dev/null && fail "rmdir" "non-empty should fail" || pass "rmdir: non-empty dir correctly refused"
unmount_fs

# ===================================================================
echo ""
echo "=== rename across directories ==="
wipe_data
mount_fs

mkdir $MNT/src_dir
mkdir $MNT/dst_dir
echo "cross-dir rename" > $MNT/src_dir/file.txt
mv $MNT/src_dir/file.txt $MNT/dst_dir/file.txt

[ ! -e $MNT/src_dir/file.txt ] && [ "$(cat $MNT/dst_dir/file.txt)" = "cross-dir rename" ] \
    && pass "rename across dirs" || fail "rename across dirs"
unmount_fs; mount_fs
[ ! -e $MNT/src_dir/file.txt ] && [ "$(cat $MNT/dst_dir/file.txt)" = "cross-dir rename" ] \
    && pass "cross-dir rename survives remount" || fail "cross-dir rename lost on remount"
unmount_fs

# ===================================================================
echo ""
echo "=== 2 parity levels: simultaneous 2-drive failure recovery ==="
wipe_data
mount_fs

for i in $(seq 1 8); do
    printf "content of file %d" "$i" > $MNT/f${i}.txt
done

d1_files=$(ls /tmp/lrt/d1/*.txt 2>/dev/null | xargs -I{} basename {} || true)
d2_files=$(ls /tmp/lrt/d2/*.txt 2>/dev/null | xargs -I{} basename {} || true)
echo "  d1: $(echo $d1_files)   d2: $(echo $d2_files)"

flush_parity $MNT/f1.txt

rm -f /tmp/lrt/d1/*.txt /tmp/lrt/d2/*.txt
echo "  d1 and d2 wiped"

all_ok=1
for f in $d1_files $d2_files; do
    num=$(echo "$f" | grep -oP '\d+')
    actual=$(cat $MNT/$f 2>&1)
    expected="content of file $num"
    if [ "$actual" = "$expected" ]; then echo "    $f: OK"
    else echo "    $f: FAIL got='$actual'"; all_ok=0; fi
done
[ "$all_ok" = "1" ] && [ -n "$d1_files" ] && [ -n "$d2_files" ] \
    && pass "2-drive failure: all files recovered from 2-level parity" \
    || fail "2-drive failure" "some files not recovered, or none on d1 or d2"
unmount_fs

# ===================================================================
echo ""
echo "=== Offline rebuild: restore d1 and d2 ==="
wipe_data
mount_fs

for i in $(seq 1 8); do printf "rebuild file %d" "$i" > $MNT/r${i}.txt; done
d1_files=$(ls /tmp/lrt/d1/*.txt 2>/dev/null | xargs -I{} basename {} || true)
d2_files=$(ls /tmp/lrt/d2/*.txt 2>/dev/null | xargs -I{} basename {} || true)
unmount_fs

rm -f /tmp/lrt/d1/*.txt /tmp/lrt/d2/*.txt

$BIN rebuild -c $CONF -d d1 2>&1 | grep "^rebuild:"
$BIN rebuild -c $CONF -d d2 2>&1 | grep "^rebuild:"

all_ok=1
for f in $d1_files; do
    num=$(echo "$f" | grep -oP '\d+')
    got=$(cat /tmp/lrt/d1/$f 2>/dev/null || echo "MISSING")
    [ "$got" = "rebuild file $num" ] || { echo "  d1/$f: got='$got'"; all_ok=0; }
done
for f in $d2_files; do
    num=$(echo "$f" | grep -oP '\d+')
    got=$(cat /tmp/lrt/d2/$f 2>/dev/null || echo "MISSING")
    [ "$got" = "rebuild file $num" ] || { echo "  d2/$f: got='$got'"; all_ok=0; }
done
[ "$all_ok" = "1" ] && [ -n "$d1_files" ] && [ -n "$d2_files" ] \
    && pass "offline rebuild of d1 and d2" \
    || fail "offline rebuild" "content mismatch, or no file on d1 or d2"

# ===================================================================
echo ""
echo "=== Live rebuild: busy-file skip ==="
wipe_data
mount_fs

# roundrobin: files 1,5 → d1;  2,6 → d2;  3,7 → d3;  4,8 → d4
for i in 1 2 3 4 5; do printf "live file %d" "$i" > $MNT/live${i}.txt; done

d1_files=$(ls /tmp/lrt/d1/live*.txt 2>/dev/null | xargs -I{} basename {} || true)
echo "  d1 files: $d1_files"

flush_parity $MNT/live1.txt

# Hold live5.txt open (it's on d1, second file there)
exec 5< $MNT/live5.txt

rm -f /tmp/lrt/d1/live*.txt   # simulate d1 data loss

rebuild_out=$($BIN rebuild -c $CONF -d d1 2>&1)
echo "$rebuild_out"

if echo "$rebuild_out" | grep -q "skip.*live5.txt.*busy"; then
    pass "live rebuild: open file skipped (busy)"
else
    fail "live rebuild" "expected busy skip for live5.txt"
fi

rebuilt=$(echo "$rebuild_out" | grep -c "^ok " || true)
[ "$rebuilt" -ge 1 ] && pass "live rebuild: $rebuilt non-busy file(s) rebuilt" \
                       || fail "live rebuild" "no files rebuilt"

# Close and rebuild again
exec 5<&-
rebuild_out2=$($BIN rebuild -c $CONF -d d1 2>&1)
echo "$rebuild_out2"
echo "$rebuild_out2" | grep -q "ok.*live5.txt" \
    && pass "live rebuild: busy file rebuilt after fd closed" \
    || fail "live rebuild" "live5.txt not rebuilt after close"

unmount_fs

# ===================================================================
echo ""
echo "=== Crash recovery: bitmap persistence + kill -9 ==="
wipe_data

# Use a short bitmap_interval so we don't wait 5 minutes
cat > /tmp/lrt/crash_recovery.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
data d3 /tmp/lrt/d3
data d4 /tmp/lrt/d4
parity 1 /tmp/lrt/parity1/liveraid.parity
parity 2 /tmp/lrt/parity2/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
parity_threads 4
bitmap_interval 3
CONFEOF

$BIN -c /tmp/lrt/crash_recovery.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

# Phase 1: write data without fsync, so dirty positions stay in the bitmap
# until the timer drain (closing a file does not flush parity).  The background
# worker saves the bitmap BEFORE draining it when save_interval_s (3s) elapses;
# the daemon is killed as soon as that bitmap is on disk, before the next
# cycle (3 s later) saves it empty.
exec 7> $MNT/crash_open.dat
for i in $(seq 1 8); do
    dd if=/dev/urandom bs=65536 count=2 >&7 2>/dev/null
done

bitmap_path=/tmp/lrt/content/liveraid.content.bitmap
saved=0
for _ in $(seq 1 100); do
    if bitmap_dirty "$bitmap_path"; then saved=1; break; fi
    sleep 0.05
done
sleep 0.5      # the checkpoint goes on to take the positions out of the log
kill -9 $(lr_pids) 2>/dev/null || true
[ "$saved" = 1 ] \
    && pass "crash recovery: bitmap saved before drain (bitmap_interval=3)" \
    || fail "crash recovery" "no bitmap with dirty positions within 5 s"

exec 7>&- 2>/dev/null || true   # close fd (daemon already dead, ignore errors)
sleep 0.5
fusermount3 -u $MNT 2>/dev/null || true   # detach orphaned FUSE endpoint
sleep 0.3

bitmap_dirty "$bitmap_path" \
    && pass "crash recovery: bitmap persists after kill -9" \
    || fail "crash recovery" "bitmap gone after kill -9"

# Phase 2: spoil the parity at the file's 16 positions (after the 4096-byte
# header) in both parity files.  The checkpoint took those positions out of
# the intent log, so only the bitmap says they are out of date: the drain
# after the remount puts them right only if the bitmap is used.  A scrub
# (read-only) then finds nothing.
for pf in /tmp/lrt/parity1/liveraid.parity /tmp/lrt/parity2/liveraid.parity; do
    dd if=/dev/urandom of=$pf bs=4096 seek=1 count=$((16 * 16)) conv=notrunc 2>/dev/null
done
> /tmp/lrt/liveraid.log
mount_fs
flush_parity $MNT/crash_open.dat    # drains the positions loaded from the bitmap

grep -q "restored the positions with out-of-date parity from the bitmap file" /tmp/lrt/liveraid.log \
    && pass "crash recovery: the remount used the bitmap" \
    || fail "crash recovery" "no bitmap restore in the log"

signal_and_wait USR1 '^scrub: \d+ positions checked' || true
unmount_fs

result=$(grep "^scrub: .* positions checked" /tmp/lrt/liveraid.log | tail -1 || true)
echo "  $result"
echo "$result" | grep -qP "^scrub: (1[6-9]|[2-9]\d|\d{3,}) positions checked, 0 parity mismatches, 0 read errors$" \
    && pass "crash recovery: parity spoiled at the bitmap's positions is right again after the drain" \
    || fail "crash recovery" "$result"

# Phase 3: verify pre-crash data is accessible (16 blocks × 64 KiB = 1 MiB)
mount_fs
expected_sz=$((8 * 2 * 65536))   # 8 batches × 2 blocks × 65536 bytes = 1048576
sz=$(stat -c '%s' $MNT/crash_open.dat 2>/dev/null || echo 0)
[ "$sz" = "$expected_sz" ] \
    && pass "crash recovery: pre-crash data file intact (size=$sz)" \
    || fail "crash recovery" "crash_open.dat size=$sz (expected $expected_sz)"
unmount_fs

# ===================================================================
echo ""
echo "=== Multiple content paths ==="
wipe_data
mkdir -p /tmp/lrt/content2

cat > /tmp/lrt/liveraid2.conf << 'EOF'
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
data d3 /tmp/lrt/d3
data d4 /tmp/lrt/d4
parity 1 /tmp/lrt/parity1/liveraid.parity
parity 2 /tmp/lrt/parity2/liveraid.parity
content /tmp/lrt/content/liveraid.content
content /tmp/lrt/content2/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
parity_threads 4
EOF

$BIN -c /tmp/lrt/liveraid2.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
echo "multi-content file" > $MNT/mctest.txt
fusermount3 -u $MNT; sleep 0.3

[ -f /tmp/lrt/content/liveraid.content ]  && pass "multi-content: primary written"  || fail "multi-content" "primary missing"
[ -f /tmp/lrt/content2/liveraid.content ] && pass "multi-content: secondary written" || fail "multi-content" "secondary missing"

rm /tmp/lrt/content/liveraid.content
$BIN -c /tmp/lrt/liveraid2.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
val=$(cat $MNT/mctest.txt)
[ "$val" = "multi-content file" ] \
    && pass "multi-content: loads from secondary when primary missing" \
    || fail "multi-content" "got '$val'"
fusermount3 -u $MNT; sleep 0.3
rm -rf /tmp/lrt/content2

# ===================================================================
echo ""
echo "=== Empty files ==="
wipe_data
mount_fs

touch $MNT/empty.txt
sz=$(stat -c '%s' $MNT/empty.txt)
[ "$sz" = "0" ] && pass "empty file: size=0 after create" || fail "empty file" "size=$sz"
unmount_fs; mount_fs
sz=$(stat -c '%s' $MNT/empty.txt)
[ "$sz" = "0" ] && pass "empty file: size=0 after remount" || fail "empty file" "size=$sz after remount"
unmount_fs

# ===================================================================
echo ""
echo "=== Directory metadata: chmod and utimens ==="
wipe_data
mount_fs

mkdir $MNT/mdtest
chmod 750 $MNT/mdtest
mode=$(stat -c '%a' $MNT/mdtest)
[ "$mode" = "750" ] && pass "dir metadata: mode=750 after chmod" || fail "dir metadata" "mode=$mode"

touch -d "2024-06-01 00:00:00 UTC" $MNT/mdtest
mtime_set=$(stat -c '%Y' $MNT/mdtest)
[ "$mtime_set" = "1717200000" ] \
    && pass "dir metadata: utimens sets the mtime" \
    || fail "dir metadata" "mtime $mtime_set after touch, want 1717200000"
unmount_fs

# The content file holds the record, and the record (not the backing
# directories, changed here behind the array's back) answers after the
# remount.
grep -q "^dir|/mdtest|40750|[0-9]*|[0-9]*|1717200000|0|[0-9]*$" /tmp/lrt/content/liveraid.content \
    && pass "dir metadata: record saved in the content file" \
    || fail "dir metadata" "record: $(grep '^dir|/mdtest|' /tmp/lrt/content/liveraid.content)"
for b in /tmp/lrt/d?/mdtest; do
    [ -d "$b" ] && chmod 755 "$b" && touch -d "2001-01-01 UTC" "$b"
done
mount_fs

mode=$(stat -c '%a' $MNT/mdtest)
[ "$mode" = "750" ] && pass "dir metadata: chmod survives remount" || fail "dir metadata" "mode=$mode after remount"

mtime_got=$(stat -c '%Y' $MNT/mdtest)
[ "$mtime_got" = "1717200000" ] \
    && pass "dir metadata: utimens survives remount" \
    || fail "dir metadata" "mtime $mtime_got after remount, want 1717200000"
unmount_fs

# ===================================================================
echo ""
echo "=== Socket: scrub and scrub repair ==="
wipe_data
mount_fs

for i in $(seq 1 5); do printf "scrub data %d" "$i" > $MNT/sd${i}.txt; done
flush_parity $MNT/sd1.txt

ctrl=/tmp/lrt/content/liveraid.content.ctrl
scrub_result=$(python3 -c "
import socket
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect('$ctrl')
s.sendall(b'scrub\n')
data = b''
while True:
    chunk = s.recv(4096)
    if not chunk: break
    data += chunk
print(data.decode().strip())
")
echo "  scrub: $scrub_result"
echo "$scrub_result" | grep -qP "^done [1-9]\d* 0 errors=0$" \
    && pass "socket scrub: 0 mismatches" \
    || fail "socket scrub" "$scrub_result"

repair_result=$(python3 -c "
import socket
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect('$ctrl')
s.sendall(b'scrub repair\n')
data = b''
while True:
    chunk = s.recv(4096)
    if not chunk: break
    data += chunk
print(data.decode().strip())
")
echo "  scrub repair: $repair_result"
echo "$repair_result" | grep -qP "^done [1-9]\d* 0 fixed=0 errors=0$" \
    && pass "socket scrub repair: 0 mismatches, 0 fixed" \
    || fail "socket scrub repair" "$repair_result"
unmount_fs

# ===================================================================
echo ""
echo "=== Position reuse after delete ==="
wipe_data
# Single-drive config so both files share the same per-drive position allocator
cat > /tmp/lrt/single.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
parity_threads 1
CONFEOF

$BIN -c /tmp/lrt/single.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

printf "x" > $MNT/pos_a.txt   # 1 block at position 0 on d1
printf "x" > $MNT/pos_b.txt   # position 1
rm $MNT/pos_a.txt              # frees position 0, below the high-water mark:
printf "x" > $MNT/pos_c.txt   # the free list (first fit) gives it out again
unmount_fs

pos_b=$(grep "|/pos_b.txt|" /tmp/lrt/content/liveraid.content | cut -d'|' -f5)
pos_c=$(grep "|/pos_c.txt|" /tmp/lrt/content/liveraid.content | cut -d'|' -f5)
echo "  pos_b.txt at parity position $pos_b, pos_c.txt at $pos_c"
[ "$pos_b" = "1" ] && [ "$pos_c" = "0" ] \
    && pass "position reuse: a position freed below the high-water mark is reused" \
    || fail "position reuse" "pos_b=$pos_b pos_c=$pos_c (expected 1 and 0)"

# ===================================================================
echo ""
echo "=== chown: uid/gid on files and dirs ==="
wipe_data
# Single-drive config (keeps it simple)
cat > /tmp/lrt/chown_test.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
parity_threads 1
CONFEOF

$BIN -c /tmp/lrt/chown_test.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

myuid=$(id -u)
mygid=$(id -g)
# A secondary group to change to; without one a chown changes nothing and
# the checks below could not fail.
alt_gid=$(id -G | tr ' ' '\n' | grep -v "^${mygid}$" | head -1 || true)
if [ -z "$alt_gid" ]; then
    skip "chown: no secondary group to change to (6 checks)"
else
echo "chown_file.txt" > $MNT/chown_file.txt
chown ${myuid}:${alt_gid} $MNT/chown_file.txt
got_uid=$(stat -c '%u' $MNT/chown_file.txt)
got_gid=$(stat -c '%g' $MNT/chown_file.txt)
[ "$got_uid" = "$myuid" ] && [ "$got_gid" = "$alt_gid" ] \
    && pass "chown file: uid/gid set immediately" \
    || fail "chown file" "uid=$got_uid gid=$got_gid (expected $myuid:$alt_gid)"

mkdir $MNT/chown_dir
chown ${myuid}:${alt_gid} $MNT/chown_dir
got_uid=$(stat -c '%u' $MNT/chown_dir)
got_gid=$(stat -c '%g' $MNT/chown_dir)
[ "$got_uid" = "$myuid" ] && [ "$got_gid" = "$alt_gid" ] \
    && pass "chown dir: uid/gid set immediately" \
    || fail "chown dir" "uid=$got_uid gid=$got_gid (expected $myuid:$alt_gid)"

# The records hold the new group; then remount and verify persistence.
unmount_fs
grep -q "^file|d1|/chown_file.txt|.*|${myuid}|${alt_gid}|[0-9]*$" /tmp/lrt/content/liveraid.content \
    && grep -q "^dir|/chown_dir|[0-7]*|${myuid}|${alt_gid}|" /tmp/lrt/content/liveraid.content \
    && pass "chown: file and dir records saved with the new group" \
    || fail "chown records" "$(grep 'chown_' /tmp/lrt/content/liveraid.content)"
$BIN -c /tmp/lrt/chown_test.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: remount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

got_uid=$(stat -c '%u' $MNT/chown_file.txt)
got_gid=$(stat -c '%g' $MNT/chown_file.txt)
[ "$got_uid" = "$myuid" ] && [ "$got_gid" = "$alt_gid" ] \
    && pass "chown file: uid/gid persists after remount" \
    || fail "chown file remount" "uid=$got_uid gid=$got_gid (expected $myuid:$alt_gid)"

got_uid=$(stat -c '%u' $MNT/chown_dir)
got_gid=$(stat -c '%g' $MNT/chown_dir)
[ "$got_uid" = "$myuid" ] && [ "$got_gid" = "$alt_gid" ] \
    && pass "chown dir: uid/gid persists after remount" \
    || fail "chown dir remount" "uid=$got_uid gid=$got_gid (expected $myuid:$alt_gid)"
fi

unmount_fs

# ===================================================================
echo ""
echo "=== Symlinks ==="
wipe_data
# Use a simple single-drive, no-parity config
cat > /tmp/lrt/symlink_test.conf << CONFEOF
data d1 /tmp/lrt/d1
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
parity_threads 1
CONFEOF

$BIN -c /tmp/lrt/symlink_test.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

# Create a regular file for the symlink to target
echo "symlink_target_content" > $MNT/target.txt

# Create a symlink pointing to a file
ln -s /target.txt $MNT/link_to_file.txt

# Create a directory and a symlink pointing to a directory
mkdir -p $MNT/real_dir
ln -s /real_dir $MNT/link_to_dir

# readlink returns the correct target
val=$(readlink $MNT/link_to_file.txt)
[ "$val" = "/target.txt" ] && pass "symlink: readlink file target" \
                            || fail "symlink: readlink file target" "got '$val'"

val=$(readlink $MNT/link_to_dir)
[ "$val" = "/real_dir" ] && pass "symlink: readlink dir target" \
                          || fail "symlink: readlink dir target" "got '$val'"

# getattr reports S_IFLNK (file type nibble = 0xa)
mode=$(stat -c '%f' $MNT/link_to_file.txt)
[ "$((16#$mode & 16#f000))" = "$((16#a000))" ] \
    && pass "symlink: getattr S_IFLNK" \
    || fail "symlink: getattr S_IFLNK" "mode=$mode"

# Only mtime is stored (to the nanosecond): atime and ctime report it too,
# not 1970.
read -r la lm lc <<< "$(stat -c '%.9X %.9Y %.9Z' $MNT/link_to_file.txt)"
[ "$la" = "$lm" ] && [ "$lc" = "$lm" ] && [ "${lm%%.*}" -gt 1000000000 ] \
    && [ "${lm#*.}" != "000000000" ] \
    && pass "symlink: atime and ctime are its mtime, which has nanoseconds" \
    || fail "symlink: times" "atime $la mtime $lm ctime $lc"

# readdir lists the symlink
ls $MNT | grep -q "link_to_file.txt" \
    && pass "symlink: readdir lists symlink" \
    || fail "symlink: readdir lists symlink"

# Remount and verify persistence
fusermount3 -u $MNT; sleep 0.3
$BIN -c /tmp/lrt/symlink_test.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: remount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

val=$(readlink $MNT/link_to_file.txt)
[ "$val" = "/target.txt" ] && pass "symlink: readlink persists after remount" \
                            || fail "symlink: readlink persists after remount" "got '$val'"

# unlink removes the symlink but leaves the target intact
rm $MNT/link_to_file.txt
[ ! -L $MNT/link_to_file.txt ] && pass "symlink: unlink removes symlink" \
                                 || fail "symlink: unlink removes symlink"
[ -f $MNT/target.txt ] && pass "symlink: target intact after unlink" \
                         || fail "symlink: target intact after unlink"

# Rename a directory containing a symlink; symlink must be accessible at new path
mkdir -p $MNT/old_dir
ln -s /target.txt $MNT/old_dir/inner_link
mv $MNT/old_dir $MNT/new_dir
val=$(readlink $MNT/new_dir/inner_link 2>/dev/null || echo "MISSING")
[ "$val" = "/target.txt" ] && pass "symlink: accessible after parent dir rename" \
                            || fail "symlink: accessible after parent dir rename" "got '$val'"

# Verify the old path is gone
val=$(readlink $MNT/old_dir/inner_link 2>/dev/null || echo "GONE")
[ "$val" = "GONE" ] && pass "symlink: not accessible at old path after rename" \
                      || fail "symlink: not accessible at old path after rename" "got '$val'"

unmount_fs

# ===================================================================
echo ""
echo "=== xattr support ==="
wipe_data
# Use the same single-drive no-parity config as the symlink tests
cat > /tmp/lrt/xattr_test.conf << CONFEOF
data d1 /tmp/lrt/d1
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
parity_threads 1
CONFEOF

$BIN -c /tmp/lrt/xattr_test.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

# Probe: check whether the underlying filesystem supports xattr
if ! python3 -c "
import os, tempfile, sys
f = tempfile.mktemp(dir='/tmp/lrt/d1')
open(f, 'w').close()
try:
    os.setxattr(f, 'user.probe', b'1')
    os.remove(f)
except OSError as e:
    os.remove(f)
    print('SKIP: underlying fs has no xattr support:', e)
    sys.exit(1)
" 2>&1; then
    skip "xattr: underlying fs has no xattr support (5 checks)"
else
    echo "hello" > $MNT/xattr_file.txt
    mkdir -p $MNT/xattr_dir

    # File: setxattr + getxattr round-trip
    python3 -c "
import os
os.setxattr('$MNT/xattr_file.txt', 'user.test', b'hello_xattr')
val = os.getxattr('$MNT/xattr_file.txt', 'user.test')
assert val == b'hello_xattr', repr(val)
" && pass "xattr: file setxattr/getxattr round-trip" \
  || fail "xattr: file setxattr/getxattr round-trip"

    # File: listxattr includes the attribute
    python3 -c "
import os
os.setxattr('$MNT/xattr_file.txt', 'user.test', b'hello_xattr')
names = os.listxattr('$MNT/xattr_file.txt')
assert 'user.test' in names, repr(names)
" && pass "xattr: file listxattr includes attribute" \
  || fail "xattr: file listxattr includes attribute"

    # File: removexattr then getxattr raises OSError
    python3 -c "
import os
os.setxattr('$MNT/xattr_file.txt', 'user.test', b'hello_xattr')
os.removexattr('$MNT/xattr_file.txt', 'user.test')
try:
    os.getxattr('$MNT/xattr_file.txt', 'user.test')
    raise AssertionError('expected OSError')
except OSError:
    pass
" && pass "xattr: file removexattr removes attribute" \
  || fail "xattr: file removexattr removes attribute"

    # Directory: setxattr + getxattr round-trip
    python3 -c "
import os
os.setxattr('$MNT/xattr_dir', 'user.dirattr', b'dir_value')
val = os.getxattr('$MNT/xattr_dir', 'user.dirattr')
assert val == b'dir_value', repr(val)
" && pass "xattr: dir setxattr/getxattr round-trip" \
  || fail "xattr: dir setxattr/getxattr round-trip"

    # Symlink: setxattr raises EPERM
    ln -s /xattr_file.txt $MNT/xattr_link
    python3 -c "
import os, errno
try:
    os.setxattr('$MNT/xattr_link', 'user.sym', b'x', follow_symlinks=False)
    raise AssertionError('expected OSError(EPERM)')
except OSError as e:
    assert e.errno == errno.EPERM, 'expected EPERM got ' + str(e.errno)
" && pass "xattr: symlink setxattr returns EPERM" \
  || fail "xattr: symlink setxattr returns EPERM"
fi

unmount_fs

# ===================================================================
echo ""
echo "=== Placement policy smoke tests (mostfree, lfs, pfrd) ==="
for placement in mostfree lfs pfrd; do
    wipe_data
    > /tmp/lrt/liveraid.log
    cat > /tmp/lrt/pl_${placement}.conf << EOF
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
data d3 /tmp/lrt/d3
data d4 /tmp/lrt/d4
parity 1 /tmp/lrt/parity1/liveraid.parity
parity 2 /tmp/lrt/parity2/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement ${placement}
parity_threads 4
EOF

    $BIN -c /tmp/lrt/pl_${placement}.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
    sleep 1.5
    if ! is_mounted; then
        fail "placement $placement" "mount failed"; continue
    fi

    all_ok=1
    for i in $(seq 1 8); do
        printf "placement %s file %d" "$placement" "$i" > $MNT/pl${i}.txt
        val=$(cat $MNT/pl${i}.txt)
        [ "$val" = "placement $placement file $i" ] || { all_ok=0; break; }
    done
    [ "$all_ok" = "1" ] && pass "placement $placement: 8 files written and read back" \
                         || fail "placement $placement" "file content mismatch"

    flush_parity $MNT/pl1.txt
    signal_and_wait USR2 '^repair: \d+ positions checked' || true
    unmount_fs

    result=$(grep "repair:" /tmp/lrt/liveraid.log | tail -1 || true)
    echo "  $placement: $result"
    if [ -n "$result" ] && check_clean_parity "$result"; then
        pass "placement $placement: parity clean"
    else
        fail "placement $placement" "$result"
    fi
done

# ===================================================================
# Tests below share a 2-drive, 1-parity config and the control socket.
cat > /tmp/lrt/two.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
parity_threads 1
CONFEOF

mount_two() {
    $BIN -c /tmp/lrt/two.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
    sleep 1.5
    if ! is_mounted; then
        echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
    fi
}

# Send one command to the control socket; print the final response line.
ctrl_cmd() {
    python3 -c "
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect('/tmp/lrt/content/liveraid.content.ctrl')
s.sendall(sys.argv[1].encode() + b'\n')
data = b''
while True:
    chunk = s.recv(4096)
    if not chunk: break
    data += chunk
print(data.decode().strip().splitlines()[-1])
" "$1"
}

# Size recorded in the content file for a vpath.
content_size() {
    grep "^file|[^|]*|$1|" /tmp/lrt/content/liveraid.content | cut -d'|' -f4
}

# ===================================================================
echo ""
echo "=== Relocating growth: parity at old positions ==="
wipe_data
mount_two

# One block each.  Round-robin alternates drives, so one drive holds a, b, e
# at positions 0, 1, 2 and the other holds c, d, f at 0, 1, 2.
for n in a c b d e f; do
    dd if=/dev/urandom of=$MNT/$n.bin bs=65536 count=1 2>/dev/null
done
cp $MNT/c.bin /tmp/lrt/c.orig
cp $MNT/b.bin /tmp/lrt/b.orig
flush_parity $MNT/f.bin

# Neither a nor d is last on its drive, so growing them moves them to new
# positions.  a vacates position 0 (shared with c); d vacates 1 (shared with b).
dd if=/dev/urandom bs=65536 count=1 2>/dev/null >> $MNT/a.bin   # relocates via write
truncate -s $((65536 * 3)) $MNT/d.bin                            # relocates via truncate
flush_parity $MNT/f.bin

scrub_result=$(ctrl_cmd scrub)
echo "  scrub: $scrub_result"
echo "$scrub_result" | grep -qP "^done [1-9]\d* 0 errors=0$" \
    && pass "relocating growth: parity clean at vacated positions" \
    || fail "relocating growth" "$scrub_result"

# The files sharing the vacated positions must still be recoverable.
for n in c b; do
    real=/tmp/lrt/d1/$n.bin
    [ -f "$real" ] || real=/tmp/lrt/d2/$n.bin
    mv "$real" /tmp/lrt/$n.gone
    cmp -s $MNT/$n.bin /tmp/lrt/$n.orig \
        && pass "relocating growth: $n.bin recovers correctly from parity" \
        || fail "relocating growth" "recovered $n.bin differs from original"
    mv /tmp/lrt/$n.gone "$real"
    rm -f /tmp/lrt/$n.orig
done
unmount_fs

# ===================================================================
echo ""
echo "=== Open handle across rename ==="
wipe_data
mount_two

# The logrotate pattern: a writer keeps its handle while the file is renamed
# and a new file is created under the old name.
exec 3>>$MNT/app.log
echo "first" >&3
mv $MNT/app.log $MNT/app.log.1
echo "new" > $MNT/app.log
echo "second-more-data" >&3
exec 3>&-

[ "$(cat $MNT/app.log.1)" = "$(printf 'first\nsecond-more-data')" ] \
    && pass "open handle: writes land in the renamed file" \
    || fail "open handle" "app.log.1 content: $(cat $MNT/app.log.1)"
[ "$(cat $MNT/app.log)" = "new" ] \
    && pass "open handle: new file under the old name untouched" \
    || fail "open handle" "app.log content: $(cat $MNT/app.log)"

# The handle's reference must be released against the renamed file: a live
# rebuild after close may not report anything busy.  (Overwrite: the files
# are there, and a plain rebuild would leave them alone.)
flush_parity $MNT/app.log.1           # parity current before rebuilding from it
rm /tmp/lrt/d?/app.log.1              # so its contents below come from parity
busy=0
for d in d1 d2; do
    out=$(ctrl_cmd "rebuild-overwrite $d")
    echo "  rebuild $d: $out"
    echo "$out" | grep -qP "^done [1-9]\d* 0 skipped=0$" || busy=1
done
[ "$busy" = "0" ] && pass "open handle: no file left busy after close" \
                  || fail "open handle" "file still marked open after close"
[ "$(cat $MNT/app.log.1)" = "$(printf 'first\nsecond-more-data')" ] \
    && pass "open handle: renamed file intact after rebuild from parity" \
    || fail "open handle" "app.log.1 after rebuild: $(cat $MNT/app.log.1)"

# Unlink while open, then keep writing through the handle.
exec 4>$MNT/gone.txt
echo "one" >&4
rm $MNT/gone.txt
dd if=/dev/urandom bs=65536 count=2 2>/dev/null >&4 || true
exec 4>&-
sleep 0.3
[ "$(ls -A $MNT | sort | tr '\n' ' ')" = "app.log app.log.1 " ] \
    && [ -z "$(ls /tmp/lrt/d?/gone.txt 2>/dev/null)" ] \
    && pass "open handle: unlinked-while-open file gone after close, from every drive too" \
    || fail "open handle" "unexpected entries: $(ls -A $MNT | tr '\n' ' ')"

# The name goes at once, not at the last close (libfuse's .fuse_hidden
# rename is taken as the unlink), the handle keeps working, and the
# directory that held the file can be removed while it is still open
# (libfuse then passes the handle's calls no path).
mkdir $MNT/held
if python3 -c "
import os, sys
mnt = sys.argv[1]
fd = os.open(mnt + '/held/f', os.O_CREAT | os.O_RDWR, 0o644)
os.write(fd, b'abc')
os.unlink(mnt + '/held/f')
assert os.listdir(mnt + '/held') == [], os.listdir(mnt + '/held')
os.rmdir(mnt + '/held')
assert not os.path.exists(mnt + '/held')
os.write(fd, b'def')
assert os.pread(fd, 6, 0) == b'abcdef'
os.ftruncate(fd, 2)
assert os.fstat(fd).st_size == 2
os.close(fd)
try:
    os.close(os.open(mnt + '/.fuse_hidden0000000100000002', os.O_CREAT | os.O_WRONLY, 0o644))
    sys.exit('a hidden-form name was created')
except PermissionError:
    pass
" "$MNT" 2>&1 | sed 's/^/  /'; [ "${PIPESTATUS[0]}" = "0" ]; then
    pass "open handle: unlink of an open file removes its name at once"
else
    fail "open handle" "unlink while open (see above)"
fi

flush_parity $MNT/app.log
scrub_result=$(ctrl_cmd scrub)
echo "  scrub: $scrub_result"
echo "$scrub_result" | grep -qP "^done [1-9]\d* 0 errors=0$" \
    && pass "open handle: parity clean" \
    || fail "open handle" "$scrub_result"
unmount_fs
! grep -q 'fuse_hidden' /tmp/lrt/content/liveraid.content \
    && [ -z "$(find /tmp/lrt/d? -name '.fuse_hidden*' 2>/dev/null)" ] \
    && pass "open handle: no hidden file left in the content file or on a drive" \
    || fail "open handle" "hidden file left behind"

s_old=$(content_size /app.log.1); s_new=$(content_size /app.log)
[ "$s_old" = "23" ] && [ "$s_new" = "4" ] \
    && pass "open handle: content file sizes follow the right files" \
    || fail "open handle" "app.log.1 size=$s_old (want 23), app.log size=$s_new (want 4)"

# ===================================================================
echo ""
echo "=== Special characters in names ==="
wipe_data
mount_two

NL_NAME=$'new\nline.txt'
echo "pipe" > "$MNT/a|b.txt"
echo "nl"   > "$MNT/$NL_NAME"
echo "bs"   > "$MNT/back\\slash|x.txt"
echo "bsn"  > "$MNT/lit\\n.txt"
mkdir "$MNT/dir|one"
chmod 750 "$MNT/dir|one"
echo "in"   > "$MNT/dir|one/f|g"
ln -s "tar|get\\x" "$MNT/l|nk"
unmount_fs
mount_two

[ "$(cat "$MNT/a|b.txt" 2>&1)" = "pipe" ] \
    && pass "special names: '|' in file name survives remount" \
    || fail "special names" "a|b.txt: $(cat "$MNT/a|b.txt" 2>&1)"
[ "$(cat "$MNT/$NL_NAME" 2>&1)" = "nl" ] \
    && pass "special names: newline in file name survives remount" \
    || fail "special names" "newline name unreadable"
[ "$(cat "$MNT/back\\slash|x.txt" 2>&1)" = "bs" ] \
    && pass "special names: backslash in file name survives remount" \
    || fail "special names" "backslash name unreadable"
[ "$(cat "$MNT/lit\\n.txt" 2>&1)" = "bsn" ] \
    && pass "special names: literal backslash-n is not turned into a newline" \
    || fail "special names" "lit\\n.txt unreadable"
[ "$(stat -c %a "$MNT/dir|one" 2>&1)" = "750" ] && [ "$(cat "$MNT/dir|one/f|g" 2>&1)" = "in" ] \
    && pass "special names: '|' in directory name, mode and contents survive" \
    || fail "special names" "dir|one: $(stat -c %a "$MNT/dir|one" 2>&1)"
[ "$(readlink "$MNT/l|nk" 2>&1)" = "tar|get\\x" ] \
    && pass "special names: '|' and backslash in symlink name and target survive" \
    || fail "special names" "l|nk -> $(readlink "$MNT/l|nk" 2>&1)"
entries=$(python3 -c "import os; print(len(os.listdir('$MNT')))")
[ "$entries" = "6" ] \
    && pass "special names: no bogus entries after remount" \
    || fail "special names" "$entries entries (want 6)"
unmount_fs
grep -q "CRC mismatch" /tmp/lrt/liveraid.log \
    && fail "special names" "CRC mismatch reported on load" \
    || pass "special names: content file CRC valid"

# ===================================================================
echo ""
echo "=== Rename over an existing entry ==="
wipe_data
mount_two

# rename(2) exactly: no "move into directory" or copy fallback.
rename_exact() {
    python3 -c "import os, sys; os.rename(sys.argv[1], sys.argv[2])" "$1" "$2"
}

# Destination on a different drive (round-robin: a and b land on different drives).
echo "aaa" > $MNT/a.txt
echo "bbb" > $MNT/b.txt
rename_exact $MNT/a.txt $MNT/b.txt
copies=0
for d in d1 d2; do
    if [ -e /tmp/lrt/$d/b.txt ]; then copies=$((copies+1)); fi
done
[ "$copies" = "1" ] && [ "$(cat $MNT/b.txt)" = "aaa" ] \
    && pass "rename over: no orphaned real file on the other drive" \
    || fail "rename over" "$copies real copies of b.txt, content: $(cat $MNT/b.txt)"

# Destination on the same drive and non-empty (c and e share a drive), then
# overwrite the renamed file in place: parity must still follow it.
for n in c d e; do
    dd if=/dev/urandom of=$MNT/$n.bin bs=65536 count=1 2>/dev/null
done
rename_exact $MNT/c.bin $MNT/e.bin
dd if=/dev/urandom of=$MNT/e.bin bs=65536 count=1 conv=notrunc 2>/dev/null
cp $MNT/e.bin /tmp/lrt/e.orig
flush_parity $MNT/e.bin
real=/tmp/lrt/d1/e.bin
[ -f "$real" ] || real=/tmp/lrt/d2/e.bin
mv "$real" /tmp/lrt/e.gone
cmp -s $MNT/e.bin /tmp/lrt/e.orig \
    && pass "rename over: parity tracks the renamed file after an in-place write" \
    || fail "rename over" "e.bin recovered from parity differs from what was written"
mv /tmp/lrt/e.gone "$real"
rm -f /tmp/lrt/e.orig

# Symlink over a file, and a file over a symlink.
echo "f1" > $MNT/f1.txt
ln -s target1 $MNT/l1
rename_exact $MNT/l1 $MNT/f1.txt
echo "f2" > $MNT/f2.txt
ln -s target2 $MNT/l2
rename_exact $MNT/f2.txt $MNT/l2
unmount_fs
mount_two

[ -L $MNT/f1.txt ] && [ "$(readlink $MNT/f1.txt)" = "target1" ] \
    && [ ! -e /tmp/lrt/d1/f1.txt ] && [ ! -e /tmp/lrt/d2/f1.txt ] \
    && pass "rename over: symlink replaces a file (real file removed)" \
    || fail "rename over" "f1.txt is not a clean symlink after symlink-over-file"
[ ! -L $MNT/l2 ] && [ "$(cat $MNT/l2)" = "f2" ] \
    && pass "rename over: file replaces a symlink" \
    || fail "rename over" "l2 is not a regular file after file-over-symlink"
dups=$(grep -cE '^(file\|[^|]*|symlink)\|/(f1\.txt|l2)\|' /tmp/lrt/content/liveraid.content || true)
[ "$dups" = "2" ] \
    && pass "rename over: one content record per name" \
    || fail "rename over" "$dups records for f1.txt and l2 (want 2)"

scrub_result=$(ctrl_cmd scrub)
echo "  scrub: $scrub_result"
echo "$scrub_result" | grep -qP "^done [1-9]\d* 0 errors=0$" \
    && pass "rename over: parity clean after remount" \
    || fail "rename over" "$scrub_result"
unmount_fs

# ===================================================================
echo ""
echo "=== rmdir: directories that only look empty ==="
wipe_data
mount_two

# Symlinks have no real file, so the backing directory is empty.
mkdir $MNT/sl_dir
ln -s anything $MNT/sl_dir/link
rmdir $MNT/sl_dir 2>/dev/null \
    && fail "rmdir" "removed a directory that still holds a symlink" \
    || pass "rmdir: directory holding only a symlink is refused"
[ -L $MNT/sl_dir/link ] \
    && pass "rmdir: symlink still present after refused rmdir" \
    || fail "rmdir" "symlink lost"
rm $MNT/sl_dir/link
rmdir $MNT/sl_dir && [ ! -e $MNT/sl_dir ] \
    && pass "rmdir: succeeds once the symlink is removed" \
    || fail "rmdir" "could not remove emptied directory"

# Files whose drive is missing: the backing directories are gone entirely.
mkdir $MNT/dd_dir
echo "kept" > $MNT/dd_dir/file.txt
flush_parity $MNT/dd_dir/file.txt
for d in d1 d2; do
    if [ -d /tmp/lrt/$d/dd_dir ]; then mv /tmp/lrt/$d/dd_dir /tmp/lrt/dd_dir.$d; fi
done
rmdir $MNT/dd_dir 2>/dev/null \
    && fail "rmdir" "removed a directory whose files are on a missing drive" \
    || pass "rmdir: directory with files on a missing drive is refused"
for d in d1 d2; do
    if [ -d /tmp/lrt/dd_dir.$d ]; then mv /tmp/lrt/dd_dir.$d /tmp/lrt/$d/dd_dir; fi
done
[ "$(cat $MNT/dd_dir/file.txt)" = "kept" ] \
    && pass "rmdir: file still present once its drive is back" \
    || fail "rmdir" "file lost after refused rmdir"
unmount_fs

# ===================================================================
echo ""
echo "=== utimens on symlinks ==="
wipe_data
mount_two

ln -s anything $MNT/tl
python3 -c "
import os, sys
os.utime(sys.argv[1], ns=(1000 * 10**9, 2000 * 10**9), follow_symlinks=False)
"  $MNT/tl
[ "$(stat -c %Y $MNT/tl)" = "2000" ] \
    && pass "symlink utimens: explicit mtime stored" \
    || fail "symlink utimens" "mtime $(stat -c %Y $MNT/tl) (want 2000)"

touch -h -a $MNT/tl      # atime only: mtime must be left alone
[ "$(stat -c %Y $MNT/tl)" = "2000" ] \
    && pass "symlink utimens: atime-only update leaves mtime unchanged" \
    || fail "symlink utimens" "mtime $(stat -c %Y $MNT/tl) after atime-only touch (want 2000)"

touch -h $MNT/tl         # both times set to now
age=$(( $(date +%s) - $(stat -c %Y $MNT/tl) ))
[ "$age" -ge 0 ] && [ "$age" -le 60 ] \
    && pass "symlink utimens: 'now' stores the current time" \
    || fail "symlink utimens" "mtime is ${age}s from now after touch"
unmount_fs

# ===================================================================
echo ""
echo "=== xattr: directories on several drives, symlinks, missing drive ==="
wipe_data
mount_two

if ! python3 -c "
import os, sys
p = '/tmp/lrt/d1/.xattr_probe'
open(p, 'w').close()
try:
    os.setxattr(p, 'user.probe', b'1')
except OSError:
    sys.exit(1)
finally:
    os.remove(p)
" 2>/dev/null; then
    skip "xattr: underlying filesystem has no user xattr support"
else
    # The attribute is set while the directory exists on one drive only; two
    # round-robin creates then give it a backing directory on both drives.
    mkdir $MNT/xd
    python3 -c "
import os, sys
os.setxattr(sys.argv[1], 'user.tag', b'v1')
" $MNT/xd
    echo one > $MNT/xd/one.txt
    echo two > $MNT/xd/two.txt
    if [ -d /tmp/lrt/d1/xd ] && [ -d /tmp/lrt/d2/xd ]; then
        python3 -c "
import os
for d in ('/tmp/lrt/d1/xd', '/tmp/lrt/d2/xd'):
    assert os.getxattr(d, 'user.tag') == b'v1', d
" 2>/dev/null \
            && pass "xattr dir: new backing directory inherits attributes" \
            || fail "xattr dir" "a backing directory is missing user.tag"
    else
        fail "xattr dir" "expected xd on both drives"
    fi
    python3 -c "
import os, sys
p = sys.argv[1]
assert os.getxattr(p, 'user.tag') == b'v1'
assert os.listxattr(p) == ['user.tag'], os.listxattr(p)
" $MNT/xd 2>/dev/null \
        && pass "xattr dir: attribute readable and listed once" \
        || fail "xattr dir" "get/list through the mount"

    python3 -c "
import os, sys, errno
p = sys.argv[1]
def err(fn):
    try:
        fn()
    except OSError as e:
        return e.errno
    return 0
assert err(lambda: os.setxattr(p, 'user.tag', b'x', os.XATTR_CREATE)) == errno.EEXIST
assert err(lambda: os.setxattr(p, 'user.none', b'x', os.XATTR_REPLACE)) == errno.ENODATA
assert os.getxattr(p, 'user.tag') == b'v1'
os.setxattr(p, 'user.tag', b'v2', os.XATTR_REPLACE)
os.setxattr(p, 'user.new', b'n', os.XATTR_CREATE)
for d in ('/tmp/lrt/d1/xd', '/tmp/lrt/d2/xd'):
    assert os.getxattr(d, 'user.tag') == b'v2', d
    assert os.getxattr(d, 'user.new') == b'n', d
" $MNT/xd 2>/dev/null \
        && pass "xattr dir: XATTR_CREATE / XATTR_REPLACE honoured on every drive" \
        || fail "xattr dir" "create/replace flags"

    # An attribute present on one backing directory only is still visible.
    python3 -c "
import os, sys
os.setxattr('/tmp/lrt/d2/xd', 'user.only2', b'two')
p = sys.argv[1]
assert os.getxattr(p, 'user.only2') == b'two'
assert sorted(os.listxattr(p)) == ['user.new', 'user.only2', 'user.tag'], os.listxattr(p)
" $MNT/xd 2>/dev/null \
        && pass "xattr dir: attributes are the union over backing directories" \
        || fail "xattr dir" "attribute on one backing directory not visible"

    python3 -c "
import os, sys, errno
p = sys.argv[1]
os.removexattr(p, 'user.tag')
os.removexattr(p, 'user.only2')
for d in ('/tmp/lrt/d1/xd', '/tmp/lrt/d2/xd'):
    assert sorted(os.listxattr(d)) == ['user.new'], (d, os.listxattr(d))
try:
    os.removexattr(p, 'user.tag')
    raise AssertionError('expected ENODATA')
except OSError as e:
    assert e.errno == errno.ENODATA, e
" $MNT/xd 2>/dev/null \
        && pass "xattr dir: remove applies to every drive, ENODATA when absent" \
        || fail "xattr dir" "remove"

    # Symlinks carry no attributes: reads are empty, writes are refused.
    ln -s one.txt $MNT/xd/link
    python3 -c "
import os, sys, errno
p = sys.argv[1]
assert os.listxattr(p, follow_symlinks=False) == []
for fn, want in ((lambda: os.getxattr(p, 'user.a', follow_symlinks=False), errno.ENODATA),
                 (lambda: os.setxattr(p, 'user.a', b'x', follow_symlinks=False), errno.EPERM),
                 (lambda: os.removexattr(p, 'user.a', follow_symlinks=False), errno.EPERM)):
    try:
        fn()
        raise AssertionError('expected an error')
    except OSError as e:
        assert e.errno == want, e
" $MNT/xd/link 2>/dev/null \
        && pass "xattr symlink: empty list, ENODATA on get, EPERM on set/remove" \
        || fail "xattr symlink" "unexpected result"

    # A file whose drive is missing still stats; its attributes read as none.
    python3 -c "
import os, sys
os.setxattr(sys.argv[1], 'user.k', b'kept')
" $MNT/xd/one.txt
    real=/tmp/lrt/d1/xd/one.txt; [ -f $real ] || real=/tmp/lrt/d2/xd/one.txt
    mv $real /tmp/lrt/one.gone
    python3 -c "
import os, sys, errno
p = sys.argv[1]
os.stat(p)
assert os.listxattr(p) == []
try:
    os.getxattr(p, 'user.k')
    raise AssertionError('expected ENODATA')
except OSError as e:
    assert e.errno == errno.ENODATA, e
" $MNT/xd/one.txt 2>/dev/null \
        && pass "xattr file: missing drive reads as no attributes" \
        || fail "xattr file" "get/list failed on a file whose drive is missing"
    mv /tmp/lrt/one.gone $real
    python3 -c "
import os, sys
assert os.getxattr(sys.argv[1], 'user.k') == b'kept'
" $MNT/xd/one.txt 2>/dev/null \
        && pass "xattr file: attribute back once the drive is" \
        || fail "xattr file" "attribute lost"
fi
unmount_fs

# ===================================================================
echo ""
echo "=== setuid/setgid cleared when content changes ==="
wipe_data
mount_two

both_modes() { echo "$(stat -c %a $MNT/$1)"; }
for f in s1 s2 s3 s4 s5 s6; do echo data > $MNT/$f; done
chmod 4755 $MNT/s1; printf x >> $MNT/s1
chmod 2775 $MNT/s2; printf x >> $MNT/s2
chmod 2765 $MNT/s3; printf x >> $MNT/s3        # setgid without group-exec is kept
chmod 4755 $MNT/s4; truncate -s 100 $MNT/s4
chmod 4755 $MNT/s5; : > $MNT/s5                 # open with O_TRUNC, no write
printf x >> $MNT/s6; chmod 4755 $MNT/s6; printf y >> $MNT/s6   # bit set after a first write
got="$(both_modes s1) $(both_modes s2) $(both_modes s3) $(both_modes s4) $(both_modes s5) $(both_modes s6)"
[ "$got" = "755 775 2765 755 755 755" ] \
    && pass "setuid/setgid: cleared by write, truncate and O_TRUNC" \
    || fail "setuid/setgid" "modes '$got' (want '755 775 2765 755 755 755')"
unmount_fs
content_mode() {
    grep "^file|[^|]*|$1|" /tmp/lrt/content/liveraid.content | cut -d'|' -f9
}
got="$(content_mode /s1) $(content_mode /s2) $(content_mode /s3) $(content_mode /s4) $(content_mode /s5) $(content_mode /s6)"
[ "$got" = "100755 100775 102765 100755 100755 100755" ] \
    && pass "setuid/setgid: content file records the cleared modes" \
    || fail "setuid/setgid" "content modes '$got'"

# ===================================================================
echo ""
echo "=== Open with O_TRUNC on an existing file ==="
wipe_data
mount_two

# Round-robin: ta on one drive, tb on the other, both at positions 0-2;
# tc follows ta at position 3 and is only there to be fsynced.
dd if=/dev/urandom of=$MNT/ta.bin bs=65536 count=3 2>/dev/null
dd if=/dev/urandom of=$MNT/tb.bin bs=65536 count=3 2>/dev/null
dd if=/dev/urandom of=$MNT/tc.bin bs=65536 count=1 2>/dev/null
cp $MNT/tb.bin /tmp/lrt/tb.orig
flush_parity $MNT/tc.bin

echo "short" > $MNT/ta.bin          # open(O_WRONLY|O_TRUNC) then a 6-byte write
flush_parity $MNT/tc.bin

scrub_result=$(ctrl_cmd scrub)
echo "  scrub: $scrub_result"
echo "$scrub_result" | grep -qP "^done [1-9]\d* 0 errors=0$" \
    && pass "O_TRUNC open: parity clean after the file shrank" \
    || fail "O_TRUNC open" "$scrub_result"

# Lose tb's real file: parity must rebuild it without ta's old blocks.
real=/tmp/lrt/d1/tb.bin; [ -f $real ] || real=/tmp/lrt/d2/tb.bin
mv $real /tmp/lrt/tb.gone
cmp -s $MNT/tb.bin /tmp/lrt/tb.orig \
    && pass "O_TRUNC open: other drive's file recovers correctly" \
    || fail "O_TRUNC open" "recovered tb.bin differs"
mv /tmp/lrt/tb.gone $real
unmount_fs
[ "$(content_size /ta.bin)" = "6" ] \
    && pass "O_TRUNC open: content file records the new size" \
    || fail "O_TRUNC open" "content size $(content_size /ta.bin) (want 6)"

# ===================================================================
echo ""
echo "=== Writes do not each cost a getxattr round trip ==="
wipe_data
$BIN -c /tmp/lrt/two.conf -d $MNT >/tmp/lrt/fuse_debug.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: mount failed"; tail -5 /tmp/lrt/fuse_debug.log; exit 1
fi
dd if=/dev/zero of=$MNT/w.bin bs=4k count=200 2>/dev/null
unmount_fs
writes=$(grep -c '^write\[' /tmp/lrt/fuse_debug.log || true)
lookups=$(grep -c '^getxattr /w.bin security.capability' /tmp/lrt/fuse_debug.log || true)
echo "  $writes writes, $lookups security.capability lookups"
[ "$writes" -ge 200 ] && [ "$lookups" -le 5 ] \
    && pass "write path: security.capability asked once per file, not per write" \
    || fail "write path" "$lookups lookups for $writes writes"
rm -f /tmp/lrt/fuse_debug.log

# ===================================================================
echo ""
echo "=== Background mount (no -f) ==="
wipe_data
# Without -f libfuse forks into the background; the launcher returns once
# the filesystem is mounted.
$BIN -c /tmp/lrt/two.conf $MNT >>/tmp/lrt/liveraid.log 2>&1
sleep 1
if ! is_mounted; then
    echo "ERROR: background mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

dd if=/dev/urandom of=$MNT/bg.bin bs=65536 count=5 2>/dev/null
cp $MNT/bg.bin /tmp/lrt/bg.orig

# fsync waits for the journal worker.  If the daemon has none the wait never
# ends, and the waiting process cannot be killed until the daemon is.
flush_parity $MNT/bg.bin &
fpid=$!
for _ in $(seq 1 100); do
    kill -0 $fpid 2>/dev/null || break
    sleep 0.1
done
if kill -0 $fpid 2>/dev/null; then
    fail "background mount" "fsync still blocked after 10 s (no journal worker?)"
    kill -9 $(lr_pids) 2>/dev/null || true
    wait $fpid 2>/dev/null || true
    unmount_fs
else
    wait $fpid && pass "background mount: fsync returns" \
               || fail "background mount" "fsync failed"

    psize=$(stat -c %s /tmp/lrt/parity1/liveraid.parity)
    [ "$psize" = "$((PHDR + 65536 * 5))" ] \
        && pass "background mount: parity written" \
        || fail "background mount" "parity file is $psize bytes (want $((PHDR + 65536 * 5)))"

    scrub_result=$(ctrl_cmd scrub)
    echo "  scrub: $scrub_result"
    [ "$scrub_result" = "done 5 0 errors=0" ] \
        && pass "background mount: control socket answers, parity clean" \
        || fail "background mount" "scrub said '$scrub_result'"

    real=/tmp/lrt/d1/bg.bin; [ -f $real ] || real=/tmp/lrt/d2/bg.bin
    mv $real /tmp/lrt/bg.gone
    cmp -s $MNT/bg.bin /tmp/lrt/bg.orig \
        && pass "background mount: file recovers from parity" \
        || fail "background mount" "recovered bg.bin differs"
    mv /tmp/lrt/bg.gone $real

    unmount_fs
    sleep 1
    if [ -n "$(lr_pids)" ]; then
        fail "background mount" "daemon still running after unmount"
        kill -9 $(lr_pids) 2>/dev/null || true
    elif [ "$(content_size /bg.bin)" = "$((65536 * 5))" ] \
         && bitmap_clean /tmp/lrt/content/liveraid.content.bitmap; then
        pass "background mount: clean shutdown saves the content file"
    else
        fail "background mount" "content file or bitmap wrong after unmount"
    fi
fi
rm -f /tmp/lrt/bg.orig

# ===================================================================
echo ""
echo "=== Parallel drain: every split of positions across threads ==="
wipe_data
mount_fs        # parity_threads 4

# A file of n blocks fsynced on its own leaves exactly n dirty positions for
# one drain.  Five positions on four threads used to hand the last thread a
# range starting past the end of the list.
alive=1
for n in $(seq 1 12); do
    dd if=/dev/urandom of=$MNT/split$n.bin bs=65536 count=$n 2>/dev/null || true
    flush_parity $MNT/split$n.bin 2>/dev/null || true
    if [ -z "$(lr_pids)" ]; then
        alive=0
        fail "parallel drain" "daemon died draining $n dirty positions"
        break
    fi
done
if [ $alive = 1 ]; then
    pass "parallel drain: 1 to 12 dirty positions on 4 threads"
    scrub_result=$(ctrl_cmd scrub)
    echo "  scrub: $scrub_result"
    echo "$scrub_result" | grep -qP "^done [1-9]\d* 0 errors=0$" \
        && pass "parallel drain: parity clean" \
        || fail "parallel drain" "$scrub_result"
fi
unmount_fs

# ===================================================================
echo ""
echo "=== Zero-length file inside another file's position range ==="
wipe_data
mount_two

# Round-robin puts X, A, C and later B on one drive, the p files on the other.
# X takes positions 0-2, A 3-5, C 6.  Deleting X and emptying A frees 0-5,
# which B then takes; A stays behind with no blocks (recorded as start 0,
# which lies in B's range).
for spec in X:3 p1:1 A:3 p2:1 C:1 p3:1; do
    dd if=/dev/urandom of=$MNT/${spec%:*} bs=65536 count=${spec#*:} 2>/dev/null
done
flush_parity $MNT/C
rm $MNT/X
: > $MNT/A
dd if=/dev/urandom of=$MNT/B bs=65536 count=6 2>/dev/null
cp $MNT/B /tmp/lrt/B.orig
flush_parity $MNT/C

real=/tmp/lrt/d1/B; [ -f $real ] || real=/tmp/lrt/d2/B
mv $real /tmp/lrt/B.gone
cmp -s $MNT/B /tmp/lrt/B.orig \
    && pass "empty file in range: the file owning the positions recovers" \
    || fail "empty file in range" "recovered B differs"
mv /tmp/lrt/B.gone $real
unmount_fs
grep -q '^file|[^|]*|/A|0|0|0|' /tmp/lrt/content/liveraid.content \
    && grep -q '^file|[^|]*|/B|393216|0|6|' /tmp/lrt/content/liveraid.content \
    && pass "empty file in range: layout is the one the test means to exercise" \
    || fail "empty file in range" "unexpected layout: $(grep '^file' /tmp/lrt/content/liveraid.content | tr '\n' ' ')"
rm -f /tmp/lrt/B.orig

# ===================================================================
echo ""
echo "=== Adding a data drive keeps existing parity valid ==="
wipe_data
mount_two
dd if=/dev/urandom of=$MNT/a.bin bs=65536 count=4 2>/dev/null
dd if=/dev/urandom of=$MNT/b.bin bs=65536 count=4 2>/dev/null
cp $MNT/a.bin /tmp/lrt/a.orig
flush_parity $MNT/b.bin
unmount_fs

sed 's|^data d2 .*|&\ndata d3 /tmp/lrt/d3|' /tmp/lrt/two.conf > /tmp/lrt/three.conf
$BIN -c /tmp/lrt/three.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

scrub_result=$(ctrl_cmd scrub)
echo "  scrub with the third drive: $scrub_result"
[ "$scrub_result" = "done 4 0 errors=0" ] \
    && pass "added drive: existing parity still matches" \
    || fail "added drive" "$scrub_result"

real=/tmp/lrt/d1/a.bin; [ -f $real ] || real=/tmp/lrt/d2/a.bin
mv $real /tmp/lrt/a.gone
cmp -s $MNT/a.bin /tmp/lrt/a.orig \
    && pass "added drive: an old file recovers from the old parity" \
    || fail "added drive" "recovered a.bin differs"
mv /tmp/lrt/a.gone $real

# New files reach the new drive and are protected like the rest.
for i in 1 2 3; do
    dd if=/dev/urandom of=$MNT/n$i.bin bs=65536 count=3 2>/dev/null
done
flush_parity $MNT/n3.bin
onnew=$(ls /tmp/lrt/d3 | head -1)
if [ -n "$onnew" ]; then
    cp $MNT/$onnew /tmp/lrt/new.orig
    mv /tmp/lrt/d3/$onnew /tmp/lrt/new.gone
    cmp -s $MNT/$onnew /tmp/lrt/new.orig \
        && pass "added drive: a file on the new drive recovers" \
        || fail "added drive" "recovered $onnew differs"
    mv /tmp/lrt/new.gone /tmp/lrt/d3/$onnew
else
    fail "added drive" "no file was placed on the new drive"
fi
unmount_fs
rm -f /tmp/lrt/a.orig /tmp/lrt/new.orig

# ===================================================================
echo ""
echo "=== Parity is not rewritten while a drive's data is unreadable ==="
wipe_data
mount_two

# F and G sit on different drives at positions 0-3.
dd if=/dev/urandom of=$MNT/F bs=65536 count=4 2>/dev/null
dd if=/dev/urandom of=$MNT/G bs=65536 count=4 2>/dev/null
cp $MNT/F /tmp/lrt/F.orig
flush_parity $MNT/G
realF=/tmp/lrt/d1/F; driveF=d1; driveG=d2
[ -f $realF ] || { realF=/tmp/lrt/d2/F; driveF=d2; driveG=d1; }
realG=/tmp/lrt/$driveG/G

mv $realF /tmp/lrt/F.gone                    # F's drive "goes missing"

flush_parity $MNT/G                          # fsync alone changes nothing
cmp -s $MNT/F /tmp/lrt/F.orig \
    && pass "missing drive: fsync of another file leaves its data recoverable" \
    || fail "missing drive" "F differs after an fsync of G"

# Really change G's second block.  Parity for position 1 cannot be recomputed
# without F, and the old parity no longer matches G: F's block there is lost.
dd if=/dev/urandom of=$MNT/G bs=65536 count=1 seek=1 conv=notrunc 2>/dev/null
flush_parity $MNT/G
cp $MNT/G /tmp/lrt/G.orig

if cat $MNT/F >/dev/null 2>&1; then
    fail "missing drive" "F read without error after G changed under it"
else
    pass "missing drive: a block with stale parity reads as an error, not as wrong data"
fi
head -c 65536 /tmp/lrt/F.orig > /tmp/lrt/F.first
dd if=$MNT/F bs=65536 count=1 2>/dev/null | cmp -s - /tmp/lrt/F.first \
    && pass "missing drive: blocks at untouched positions still recover" \
    || fail "missing drive" "F's first block no longer recovers"
grep -q "parity is stale at 1 position" /tmp/lrt/liveraid.log \
    && pass "missing drive: the stale position is reported" \
    || fail "missing drive" "no stale-parity message in the log"

# Rebuilding F's drive cannot produce F, and says why.
out=$($BIN rebuild -c /tmp/lrt/two.conf -d $driveF 2>&1 || true)
echo "$out" | grep -q "^fail /F parity not current at block 1$" && [ ! -e $realF ] \
    && pass "missing drive: live rebuild refuses the stale block" \
    || fail "missing drive" "live rebuild said: $(echo "$out" | tr '\n' ';')"

# F's drive comes back.  Rebuilding G's drive now fails for G (its parity is
# still stale) but must leave the G that is there alone; the end of a rebuild
# also retries the stale positions, which can now be brought up to date.
mv /tmp/lrt/F.gone $realF
out=$($BIN rebuild -c /tmp/lrt/two.conf -d $driveG -o 2>&1 || true)
echo "$out" | grep -q "^fail /G parity not current at block 1$" \
    && cmp -s $realG /tmp/lrt/G.orig \
    && [ -z "$(ls -A /tmp/lrt/$driveG | grep -v '^G$' | grep -v '^\.liveraid-drive$')" ] \
    && pass "missing drive: a failed rebuild leaves the existing file untouched" \
    || fail "missing drive" "rebuild of $driveG said: $(echo "$out" | tr '\n' ';')"
# Without -o a file that is present is not touched at all.
out=$($BIN rebuild -c /tmp/lrt/two.conf -d $driveG 2>&1 || true)
echo "$out" | grep -q "^skip /G present$" && cmp -s $realG /tmp/lrt/G.orig \
    && pass "missing drive: a plain rebuild leaves a file that is present alone" \
    || fail "missing drive" "plain rebuild of $driveG said: $(echo "$out" | tr '\n' ';')"
flush_parity $MNT/G
scrub_result=$(ctrl_cmd scrub)
echo "  scrub after the drive returned: $scrub_result"
[ "$scrub_result" = "done 4 0 errors=0" ] \
    && grep -q "parity is current again" /tmp/lrt/liveraid.log \
    && pass "missing drive: parity is brought up to date once the data is back" \
    || fail "missing drive" "scrub said '$scrub_result'"

# Same again, but unmount with the position still stale: it must survive in
# the bitmap file, stop an offline rebuild, and be retried by the next mount.
mv $realF /tmp/lrt/F.gone
dd if=/dev/urandom of=$MNT/G bs=65536 count=1 seek=2 conv=notrunc 2>/dev/null
flush_parity $MNT/G
cp $MNT/G /tmp/lrt/G.orig
unmount_fs
bitmap_dirty /tmp/lrt/content/liveraid.content.bitmap \
    && pass "missing drive: stale positions are saved at unmount" \
    || fail "missing drive" "no bitmap file after unmounting with stale parity"
out=$($BIN rebuild -c /tmp/lrt/two.conf -d $driveF 2>&1 || true)
echo "$out" | grep -q "parity is not current at pos 2" \
    && echo "$out" | grep -q "FAIL /F" && [ -z "$(ls /tmp/lrt/$driveF)" ] \
    && pass "missing drive: offline rebuild refuses the stale block" \
    || fail "missing drive" "offline rebuild said: $(echo "$out" | tr '\n' ';')"

mv /tmp/lrt/F.gone $realF
# With F back, the offline rebuild of G's drive, told to overwrite, also stops
# at the stale position, and leaves the G that is there as it was (it builds
# into a temporary name, which it removes).
out=$($BIN rebuild -c /tmp/lrt/two.conf -d $driveG -o 2>&1 || true)
echo "$out" | grep -q "parity is not current at pos 2" \
    && echo "$out" | grep -q "FAIL /G" && cmp -s $realG /tmp/lrt/G.orig \
    && [ -z "$(ls -A /tmp/lrt/$driveG | grep -v '^G$' | grep -v '^\.liveraid-drive$')" ] \
    && pass "missing drive: a failed offline rebuild leaves the existing file untouched" \
    || fail "missing drive" "offline rebuild of $driveG said: $(echo "$out" | tr '\n' ';'); $(ls -A /tmp/lrt/$driveG | tr '\n' ' ')"
mount_two
flush_parity $MNT/G
scrub_result=$(ctrl_cmd scrub)
echo "  scrub after remount: $scrub_result"
mv $realF /tmp/lrt/F.gone
if [ "$scrub_result" = "done 4 0 errors=0" ] && cmp -s $MNT/F /tmp/lrt/F.orig; then
    pass "missing drive: the next mount brings the saved positions up to date"
else
    fail "missing drive" "after remount: scrub '$scrub_result' or F differs"
fi
mv /tmp/lrt/F.gone $realF
unmount_fs
bitmap_clean /tmp/lrt/content/liveraid.content.bitmap \
    && pass "missing drive: bitmap file empty once nothing is stale" \
    || fail "missing drive" "bitmap file still lists positions"
rm -f /tmp/lrt/F.orig /tmp/lrt/F.first /tmp/lrt/G.orig

# ===================================================================
# Tests 32 onwards: review of 2026-12-10 (see KNOWN_ISSUES.md).
CONTENT=/tmp/lrt/content/liveraid.content

# Mount with a given config and report failure instead of exiting, for tests
# that expect the mount to be refused.  Prints the daemon's output.
try_mount() {
    local conf=$1
    timeout 10 $BIN -c $conf -f $MNT 2>&1 &
    local pid=$!
    sleep 1.5
    if is_mounted; then
        fusermount3 -u $MNT 2>/dev/null || true
        wait $pid 2>/dev/null || true
        return 0
    fi
    wait $pid 2>/dev/null || true
    return 1
}

# Wait (up to 15 s) for a line matching the pattern in the daemon's log.
wait_log() {
    for _ in $(seq 1 150); do
        grep -q "$1" /tmp/lrt/liveraid.log 2>/dev/null && return 0
        sleep 0.1
    done
    return 1
}

# kill -9 the daemon and detach the dead mount.
crash_fs() {
    kill -9 $(lr_pids) 2>/dev/null || true
    sleep 0.3
    fusermount3 -u $MNT 2>/dev/null || true
    sleep 0.3
}

# fsync a directory through the mount.
fsync_dir() {
    python3 -c "
import os, sys
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECTORY)
os.fsync(fd)
os.close(fd)
" "$1"
}

# ===================================================================
echo ""
echo "=== Shrinking truncate that ends inside a block ==="
wipe_data
mount_two

# A and B sit on different drives at positions 0-1.
dd if=/dev/urandom of=$MNT/A bs=65536 count=2 2>/dev/null
dd if=/dev/urandom of=$MNT/B bs=65536 count=2 2>/dev/null
cp $MNT/B /tmp/lrt/B.orig
flush_parity $MNT/B
truncate -s $((65536 + 100)) $MNT/A          # cuts A's second block short
flush_parity $MNT/B
realB=/tmp/lrt/d2/B; [ -f $realB ] || realB=/tmp/lrt/d1/B
mv $realB /tmp/lrt/B.gone
cmp -s $MNT/B /tmp/lrt/B.orig \
    && pass "truncate in block: the other drive's file still recovers" \
    || fail "truncate in block" "B recovered from parity differs"
mv /tmp/lrt/B.gone $realB
scrub_result=$(ctrl_cmd scrub)
[ "$scrub_result" = "done 2 0 errors=0" ] \
    && pass "truncate in block: parity matches" \
    || fail "truncate in block" "scrub said '$scrub_result'"

# Growing it back within the same block must do no harm either.
truncate -s $((65536 + 5000)) $MNT/A
flush_parity $MNT/B
[ "$(ctrl_cmd scrub)" = "done 2 0 errors=0" ] \
    && pass "truncate in block: parity matches after growing back" \
    || fail "truncate in block" "scrub after regrow: $(ctrl_cmd scrub)"
rm -f /tmp/lrt/B.orig

# ===================================================================
echo ""
echo "=== O_APPEND handle: page writeback lands in place ==="
dd if=/dev/zero of=$MNT/ap.bin bs=4096 count=4 2>/dev/null
python3 -c "
import os, mmap, sys
fd = os.open(sys.argv[1], os.O_RDWR | os.O_APPEND)
m = mmap.mmap(fd, 0)
m[0:4] = b'HEAD'
m.flush()
m.close()
os.close(fd)
" $MNT/ap.bin
[ "$(stat -c %s $MNT/ap.bin)" = "16384" ] && [ "$(head -c 4 $MNT/ap.bin)" = "HEAD" ] \
    && pass "O_APPEND: mmap write through an append handle changes the file in place" \
    || fail "O_APPEND" "size $(stat -c %s $MNT/ap.bin), head '$(head -c 4 $MNT/ap.bin | tr -c 'A-Z' '.')'"
echo -n "tail" >> $MNT/ap.bin
[ "$(stat -c %s $MNT/ap.bin)" = "16388" ] && [ "$(tail -c 4 $MNT/ap.bin)" = "tail" ] \
    && pass "O_APPEND: appends still append" \
    || fail "O_APPEND" "after >>: size $(stat -c %s $MNT/ap.bin)"

# ===================================================================
echo ""
echo "=== fsync on a directory ==="
mkdir $MNT/fd_dir
echo doc > $MNT/fd_dir/doc.tmp
mv $MNT/fd_dir/doc.tmp $MNT/fd_dir/doc
fsync_dir $MNT/fd_dir && fsync_dir $MNT \
    && pass "fsyncdir: succeeds on a directory and on the root" \
    || fail "fsyncdir" "fsync of a directory failed"
unmount_fs

# ===================================================================
echo ""
echo "=== One process per array ==="
wipe_data
mount_two
echo one > $MNT/one.txt
first_pid=$(lr_pids)

mkdir -p /tmp/lrt/mount2
out=$(timeout 10 $BIN -c /tmp/lrt/two.conf -f /tmp/lrt/mount2 2>&1) && rc=0 || rc=$?
[ "$rc" != "0" ] && echo "$out" | grep -q "already in use" \
    && ! grep -q mount2 /proc/mounts && [ "$(lr_pids)" = "$first_pid" ] \
    && pass "single instance: a second mount of the same array is refused" \
    || fail "single instance" "rc=$rc out: $(echo "$out" | tr '\n' ';')"
rmdir /tmp/lrt/mount2 2>/dev/null || true

# An offline rebuild must not run under a live mount whose socket is gone.
mv $CONTENT.ctrl /tmp/lrt/ctrl.moved
cp /tmp/lrt/d1/one.txt /tmp/lrt/one.before 2>/dev/null || cp /tmp/lrt/d2/one.txt /tmp/lrt/one.before
out=$($BIN rebuild -c /tmp/lrt/two.conf -d d1 -o 2>&1) && rc=0 || rc=$?
[ "$rc" != "0" ] && echo "$out" | grep -q "Not rebuilding underneath it" \
    && pass "single instance: offline rebuild refuses while the array is mounted" \
    || fail "single instance" "rebuild rc=$rc out: $(echo "$out" | tr '\n' ';')"
mv /tmp/lrt/ctrl.moved $CONTENT.ctrl
rm -f /tmp/lrt/one.before

# Unmount and mount again with no pause: the new process waits for the old
# one to finish saving instead of starting from the content file it is
# about to replace.
echo two > $MNT/two.txt
fusermount3 -u $MNT
$BIN -c /tmp/lrt/two.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
for i in $(seq 1 50); do is_mounted && break; sleep 0.1; done
sleep 0.3
[ "$(cat $MNT/one.txt 2>/dev/null)" = "one" ] && [ "$(cat $MNT/two.txt 2>/dev/null)" = "two" ] \
    && [ "$(lr_pids | wc -l)" = "1" ] \
    && pass "single instance: immediate remount sees everything the last session wrote" \
    || fail "single instance" "after immediate remount: $(ls $MNT 2>&1 | tr '\n' ' '), pids $(lr_pids)"
! grep -q "not clean" /tmp/lrt/liveraid.log \
    && pass "single instance: the handover is a clean shutdown" \
    || fail "single instance" "log says the shutdown was not clean"

# ===================================================================
echo ""
echo "=== Control socket clients cannot stop or kill the daemon ==="
dd if=/dev/urandom of=$MNT/s.bin bs=65536 count=8 2>/dev/null
flush_parity $MNT/s.bin
pid=$(lr_pids)

# Clients that send a command and hang up without reading the answer.  With
# every connection slot taken the daemon answers "error busy" and closes at
# once, so a client's send can fail (EPIPE): that is not what is tested.
python3 -c "
import socket
for i in range(30):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.connect('$CONTENT.ctrl')
        s.sendall(b'rebuild-overwrite d1\n' if i % 2 else b'scrub\n')
    except OSError:
        pass
    s.close()
"
sleep 0.5
scrub_result=$(ctrl_cmd scrub)
[ "$(lr_pids)" = "$pid" ] && echo "$scrub_result" | grep -q "^done [1-9][0-9]* 0 errors=0$" \
    && pass "ctrl: clients that hang up do not kill the daemon" \
    || fail "ctrl" "after clients hung up: pid $(lr_pids) (was $pid), scrub said '$scrub_result'"

# A client that connects and says nothing, still connected at unmount.
python3 -c "
import socket, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect('$CONTENT.ctrl')
time.sleep(30)
" &
idle_client=$!
sleep 0.3
echo three > $MNT/three.txt
fusermount3 -u $MNT
gone=0
for i in $(seq 1 50); do [ -n "$(lr_pids)" ] || { gone=1; break; }; sleep 0.1; done
[ "$gone" = "1" ] \
    && pass "ctrl: an idle client does not hold up the unmount" \
    || fail "ctrl" "daemon still running 5 s after unmount"
kill $idle_client 2>/dev/null || true
wait $idle_client 2>/dev/null || true
grep -q "^file|[^|]*|/three.txt|" $CONTENT \
    && pass "ctrl: content file saved at that unmount" \
    || fail "ctrl" "three.txt missing from the content file"
[ ! -e $CONTENT.log ] && bitmap_clean $CONTENT.bitmap \
    && pass "clean unmount leaves no intent log and an empty bitmap" \
    || fail "clean unmount" "left: $(ls /tmp/lrt/content | tr '\n' ' ')"

# ===================================================================
echo ""
echo "=== Signals: SIGTERM shuts down cleanly, and cannot cut the save short ==="
mount_two
echo four > $MNT/four.txt
kill -TERM $(lr_pids)
gone=0
for i in $(seq 1 50); do [ -n "$(lr_pids)" ] || { gone=1; break; }; sleep 0.1; done
[ "$gone" = "1" ] && ! is_mounted \
    && grep -q "^file|[^|]*|/four.txt|" $CONTENT && [ ! -e $CONTENT.log ] \
    && pass "signals: SIGTERM unmounts and saves" \
    || fail "signals" "after SIGTERM: gone=$gone, content has four.txt: $(grep -c four.txt $CONTENT)"

mount_two
echo five > $MNT/five.txt
pid=$(lr_pids)
fusermount3 -u $MNT
kill -TERM $pid 2>/dev/null || true          # what a service manager does next
kill -INT  $pid 2>/dev/null || true
for i in $(seq 1 50); do [ -n "$(lr_pids)" ] || break; sleep 0.1; done
grep -q "^file|[^|]*|/five.txt|" $CONTENT && [ ! -e $CONTENT.log ] \
    && pass "signals: a signal right after unmount does not lose the save" \
    || fail "signals" "five.txt missing from the content file"

# ===================================================================
echo ""
echo "=== Content file: damaged, missing and stale copies ==="
wipe_data
cat > /tmp/lrt/twocontent.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/content/liveraid.content
content /tmp/lrt/parity2/liveraid.content2
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
CONFEOF
C2=/tmp/lrt/parity2/liveraid.content2

$BIN -c /tmp/lrt/twocontent.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
for i in 1 2 3 4; do echo "c$i" > $MNT/c$i.txt; done
unmount_fs
cp $CONTENT /tmp/lrt/content.old              # generation N: four files
$BIN -c /tmp/lrt/twocontent.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
echo c5 > $MNT/c5.txt
unmount_fs

# First copy cut short (a save that hit a full disk): the second is used.
head -c 120 $CONTENT > /tmp/lrt/content.cut && cp /tmp/lrt/content.cut $CONTENT
$BIN -c /tmp/lrt/twocontent.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
[ "$(ls $MNT | wc -l)" = "5" ] && [ "$(cat $MNT/c5.txt)" = "c5" ] \
    && pass "content: a truncated first copy is passed over for the intact one" \
    || fail "content" "files after mount: $(ls $MNT | tr '\n' ' ')"
unmount_fs
cmp -s $CONTENT $C2 && grep -q "^# crc32:" $CONTENT \
    && pass "content: the damaged copy is rewritten by the next save" \
    || fail "content" "copies differ after the save"

# First copy stale (it missed the last save): the newer one wins.
cp /tmp/lrt/content.old $CONTENT
$BIN -c /tmp/lrt/twocontent.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
[ -e $MNT/c5.txt ] \
    && pass "content: the newest copy wins over an older first copy" \
    || fail "content" "c5.txt missing: the stale copy was loaded"
unmount_fs

# Every copy damaged: refuse, and leave them as they are.
cp /tmp/lrt/content.cut $CONTENT
cp /tmp/lrt/content.cut $C2
out=$(try_mount /tmp/lrt/twocontent.conf) && rc=0 || rc=$?
[ "$rc" != "0" ] && echo "$out" | grep -q "no usable content file" \
    && cmp -s $CONTENT /tmp/lrt/content.cut && cmp -s $C2 /tmp/lrt/content.cut \
    && pass "content: no usable copy refuses the mount and overwrites nothing" \
    || fail "content" "rc=$rc out: $(echo "$out" | tr '\n' ';')"

# A copy that cannot be read is not an empty array either.
rm -f $C2
cp /tmp/lrt/content.old $CONTENT
chmod 000 $CONTENT
out=$(try_mount /tmp/lrt/twocontent.conf) && rc=0 || rc=$?
chmod 644 $CONTENT
[ "$rc" != "0" ] && cmp -s $CONTENT /tmp/lrt/content.old \
    && pass "content: an unreadable content file refuses the mount" \
    || fail "content" "rc=$rc out: $(echo "$out" | tr '\n' ';')"

# No content file at all, but parity that holds data: not a new array.
mv $CONTENT /tmp/lrt/content.away
out=$(try_mount /tmp/lrt/twocontent.conf) && rc=0 || rc=$?
[ "$rc" != "0" ] && echo "$out" | grep -q "parity file .* is not empty" && [ ! -e $CONTENT ] \
    && pass "content: missing content file with parity present refuses the mount" \
    || fail "content" "rc=$rc out: $(echo "$out" | tr '\n' ';')"
mv /tmp/lrt/content.away $CONTENT

# A different blocksize, or a drive under another name: refused.
sed 's/^blocksize 64$/blocksize 128/' /tmp/lrt/twocontent.conf > /tmp/lrt/bs.conf
out=$(try_mount /tmp/lrt/bs.conf) && rc=0 || rc=$?
[ "$rc" != "0" ] && echo "$out" | grep -q "cannot be changed" && cmp -s $CONTENT /tmp/lrt/content.old \
    && pass "content: a changed blocksize refuses the mount" \
    || fail "content" "blocksize: rc=$rc out: $(echo "$out" | tr '\n' ';')"
sed 's/^data d2 /data second /' /tmp/lrt/twocontent.conf > /tmp/lrt/ren.conf
out=$(try_mount /tmp/lrt/ren.conf) && rc=0 || rc=$?
[ "$rc" != "0" ] && echo "$out" | grep -q "not in the config" && cmp -s $CONTENT /tmp/lrt/content.old \
    && pass "content: a renamed drive refuses the mount and drops nothing" \
    || fail "content" "renamed drive: rc=$rc out: $(echo "$out" | tr '\n' ';')"
rm -f /tmp/lrt/content.old /tmp/lrt/content.cut /tmp/lrt/bs.conf /tmp/lrt/ren.conf $C2

# ===================================================================
echo ""
echo "=== Parity levels: missing, replaced, added, and one that missed a session ==="
wipe_data
mount_fs                                      # 4 drives, 2 levels
for i in 1 2 3 4; do dd if=/dev/urandom of=$MNT/p$i.bin bs=65536 count=3 2>/dev/null; done
cp $MNT/p1.bin /tmp/lrt/p1.orig
flush_parity $MNT/p1.bin
unmount_fs
grep -q "^# parity_valid: 1 2$" $CONTENT \
    && pass "parity levels: both recorded as in use" \
    || fail "parity levels" "content says: $(grep parity_valid $CONTENT)"

# Level 1's file is gone (its disk is not mounted): not recreated, not used,
# and level 2 alone still recovers a missing file.
mv /tmp/lrt/parity1/liveraid.parity /tmp/lrt/parity1.away
> /tmp/lrt/liveraid.log
mount_fs
[ ! -e /tmp/lrt/parity1/liveraid.parity ] && grep -q "parity level 1 is unavailable" /tmp/lrt/liveraid.log \
    && pass "parity levels: a missing parity file is reported and not recreated" \
    || fail "parity levels" "parity file recreated, or no warning"
grep -q "^# parity_valid: 2$" $CONTENT \
    && pass "parity levels: the level is recorded as out of use before serving" \
    || fail "parity levels" "content says: $(grep parity_valid $CONTENT)"
real1=$(ls /tmp/lrt/d*/p1.bin)
mv $real1 /tmp/lrt/p1.gone
cmp -s $MNT/p1.bin /tmp/lrt/p1.orig \
    && pass "parity levels: the remaining level recovers a missing file" \
    || fail "parity levels" "p1.bin did not recover from level 2"
mv /tmp/lrt/p1.gone $real1
# Change data while level 1 is away: its old file is now out of date.
dd if=/dev/urandom of=$MNT/p2.bin bs=65536 count=3 conv=notrunc 2>/dev/null
cp $MNT/p2.bin /tmp/lrt/p2.orig
flush_parity $MNT/p2.bin
unmount_fs

# The old file comes back.  It missed a session and must not be trusted as
# it is: it is rewritten in full and only then used.
mv /tmp/lrt/parity1.away /tmp/lrt/parity1/liveraid.parity
> /tmp/lrt/liveraid.log
mount_fs
wait_log "parity level(s) 1 written in full and in use" && sleep 0.3 \
    && grep -q "^# parity_valid: 1 2$" $CONTENT \
    && pass "parity levels: a level that missed a session is rewritten before use" \
    || fail "parity levels" "log: $(grep -i 'parity level' /tmp/lrt/liveraid.log | tr '\n' ';')"
scrub_result=$(ctrl_cmd scrub)
[ "$scrub_result" = "done 3 0 errors=0" ] \
    && pass "parity levels: both levels match after the rewrite" \
    || fail "parity levels" "scrub said '$scrub_result'"
# Two files missing at once needs both levels.
real2=$(ls /tmp/lrt/d*/p2.bin)
mv $real1 /tmp/lrt/p1.gone; mv $real2 /tmp/lrt/p2.gone
cmp -s $MNT/p1.bin /tmp/lrt/p1.orig && cmp -s $MNT/p2.bin /tmp/lrt/p2.orig \
    && pass "parity levels: two missing files recover with the rewritten level" \
    || fail "parity levels" "two-file recovery failed after the rewrite"
mv /tmp/lrt/p1.gone $real1; mv /tmp/lrt/p2.gone $real2
unmount_fs

# A replaced parity disk: the operator puts an empty file there.
rm -f /tmp/lrt/parity2/liveraid.parity
: > /tmp/lrt/parity2/liveraid.parity
> /tmp/lrt/liveraid.log
mount_fs
grep -q "parity level 2 .* is empty although the array holds data" /tmp/lrt/liveraid.log \
    && wait_log "parity level(s) 2 written in full and in use" \
    && [ "$(ctrl_cmd scrub)" = "done 3 0 errors=0" ] \
    && pass "parity levels: an empty replacement file is filled and put into use" \
    || fail "parity levels" "log: $(grep -i 'parity level' /tmp/lrt/liveraid.log | tr '\n' ';')"
unmount_fs
rm -f /tmp/lrt/p1.orig /tmp/lrt/p2.orig

# A new level added to an array with data.
wipe_data
mount_two                                     # 2 drives, 1 level
dd if=/dev/urandom of=$MNT/n1.bin bs=65536 count=2 2>/dev/null
dd if=/dev/urandom of=$MNT/n2.bin bs=65536 count=2 2>/dev/null
cp $MNT/n1.bin /tmp/lrt/n1.orig; cp $MNT/n2.bin /tmp/lrt/n2.orig
unmount_fs
cat > /tmp/lrt/twolevels.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
parity 1 /tmp/lrt/parity1/liveraid.parity
parity 2 /tmp/lrt/parity2/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
CONFEOF
> /tmp/lrt/liveraid.log
$BIN -c /tmp/lrt/twolevels.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
wait_log "parity level(s) 2 written in full and in use" \
    && pass "parity levels: an added level is filled without a manual repair" \
    || fail "parity levels" "log: $(grep -i 'parity level' /tmp/lrt/liveraid.log | tr '\n' ';')"
mv /tmp/lrt/d1/n1.bin /tmp/lrt/n1.gone; mv /tmp/lrt/d2/n2.bin /tmp/lrt/n2.gone
cmp -s $MNT/n1.bin /tmp/lrt/n1.orig && cmp -s $MNT/n2.bin /tmp/lrt/n2.orig \
    && pass "parity levels: both drives' files recover once the new level is in use" \
    || fail "parity levels" "double recovery with the added level failed"
mv /tmp/lrt/n1.gone /tmp/lrt/d1/n1.bin; mv /tmp/lrt/n2.gone /tmp/lrt/d2/n2.bin
unmount_fs

# A bitmap file that cannot be read: where parity is stale is unknown, so
# all of it is recomputed.
echo "garbage" > $CONTENT.bitmap
> /tmp/lrt/liveraid.log
$BIN -c /tmp/lrt/twolevels.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
grep -q "all parity will be recomputed" /tmp/lrt/liveraid.log \
    && wait_log "parity level(s) 1, 2 written in full and in use" \
    && [ "$(ctrl_cmd scrub)" = "done 2 0 errors=0" ] \
    && pass "bitmap: an unusable bitmap file leads to a full parity rewrite" \
    || fail "bitmap" "log: $(grep -i 'parity\|bitmap' /tmp/lrt/liveraid.log | tr '\n' ';')"
unmount_fs
rm -f /tmp/lrt/n1.orig /tmp/lrt/n2.orig /tmp/lrt/twolevels.conf

# Reordering the data lines invalidates all parity; it is rewritten.
wipe_data
mount_two
dd if=/dev/urandom of=$MNT/o1.bin bs=65536 count=2 2>/dev/null
dd if=/dev/urandom of=$MNT/o2.bin bs=65536 count=2 2>/dev/null
cp $MNT/o1.bin /tmp/lrt/o1.orig
unmount_fs
cat > /tmp/lrt/swapped.conf << 'CONFEOF'
data d2 /tmp/lrt/d2
data d1 /tmp/lrt/d1
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
CONFEOF
> /tmp/lrt/liveraid.log
$BIN -c /tmp/lrt/swapped.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
grep -q "order of the .data. lines has changed" /tmp/lrt/liveraid.log \
    && wait_log "parity level(s) 1 written in full and in use" \
    && pass "drive order: a changed order is detected and parity rewritten" \
    || fail "drive order" "log: $(grep -i 'order\|parity level' /tmp/lrt/liveraid.log | tr '\n' ';')"
realo=$(ls /tmp/lrt/d*/o1.bin)
mv $realo /tmp/lrt/o1.gone
cmp -s $MNT/o1.bin /tmp/lrt/o1.orig \
    && pass "drive order: files recover from the rewritten parity" \
    || fail "drive order" "o1.bin did not recover after the reorder"
mv /tmp/lrt/o1.gone $realo
unmount_fs
rm -f /tmp/lrt/o1.orig /tmp/lrt/swapped.conf

# ===================================================================
echo ""
echo "=== Directory rename ==="
wipe_data
mount_two
mkdir $MNT/src $MNT/p
for i in 1 2 3 4; do echo "s$i" > $MNT/src/s$i.txt; done     # on both drives
ln -s s1.txt $MNT/src/link

# Into another parent, whose backing directory exists on one drive only.
mv $MNT/src $MNT/p/moved
ok=1
for i in 1 2 3 4; do [ "$(cat $MNT/p/moved/s$i.txt 2>/dev/null)" = "s$i" ] || ok=0; done
[ "$ok" = "1" ] && [ "$(readlink $MNT/p/moved/link)" = "s1.txt" ] && [ ! -e $MNT/src ] \
    && pass "dir rename: into another parent, files on every drive follow" \
    || fail "dir rename" "after mv: $(ls -R $MNT 2>&1 | tr '\n' ' ')"

# Onto a non-empty directory: refused, both trees as they were.
mkdir $MNT/full
echo keep > $MNT/full/keep.txt
err=$(python3 -c "
import os, sys, errno
try:
    os.rename(sys.argv[1], sys.argv[2])
    print('renamed')
except OSError as e:
    print(errno.errorcode[e.errno])
" $MNT/p/moved $MNT/full)
[ "$err" = "ENOTEMPTY" ] && [ "$(cat $MNT/full/keep.txt)" = "keep" ] \
    && [ "$(cat $MNT/p/moved/s3.txt)" = "s3" ] && [ "$(ls $MNT/full | wc -l)" = "1" ] \
    && pass "dir rename: onto a non-empty directory is refused, nothing moved" \
    || fail "dir rename" "rename onto non-empty dir: $err; full: $(ls $MNT/full | tr '\n' ' ')"

# Onto a file: refused.
err=$(python3 -c "
import os, sys, errno
try:
    os.rename(sys.argv[1], sys.argv[2])
    print('renamed')
except OSError as e:
    print(errno.errorcode[e.errno])
" $MNT/p/moved $MNT/full/keep.txt)
[ "$err" = "ENOTDIR" ] && [ "$(cat $MNT/full/keep.txt)" = "keep" ] \
    && pass "dir rename: onto a file is refused" \
    || fail "dir rename" "rename onto file: $err"

# Onto an empty directory: replaces it.
mkdir $MNT/empty
chmod 700 $MNT/p/moved
python3 -c "import os, sys; os.rename(sys.argv[1], sys.argv[2])" $MNT/p/moved $MNT/empty
[ "$(cat $MNT/empty/s2.txt 2>/dev/null)" = "s2" ] && [ ! -e $MNT/p/moved ] \
    && [ "$(stat -c %a $MNT/empty)" = "700" ] \
    && pass "dir rename: onto an empty directory replaces it" \
    || fail "dir rename" "after rename onto empty dir: $(ls -R $MNT 2>&1 | tr '\n' ' ')"
unmount_fs
mount_two
ok=1
for i in 1 2 3 4; do [ "$(cat $MNT/empty/s$i.txt 2>/dev/null)" = "s$i" ] || ok=0; done
[ "$ok" = "1" ] && [ "$(stat -c %a $MNT/empty)" = "700" ] && [ ! -e $MNT/src ] \
    && pass "dir rename: the result survives a remount" \
    || fail "dir rename" "after remount: $(ls -R $MNT 2>&1 | tr '\n' ' ')"
unmount_fs

# ===================================================================
echo ""
echo "=== Crash: namespace changes since the last save are not lost ==="
wipe_data
mount_two                                     # bitmap_interval default: no periodic save
dd if=/dev/urandom of=$MNT/old.bin bs=65536 count=2 2>/dev/null
dd if=/dev/urandom of=$MNT/del.bin bs=65536 count=2 2>/dev/null
echo small > $MNT/grow.txt
mkdir $MNT/olddir
echo x > $MNT/olddir/x.txt
unmount_fs                                    # all of the above is in the content file
mount_two

# After the save: create (with fsync), delete, grow without fsync, mkdir,
# rename a directory, rename a file into place and fsync its directory.
python3 -c "
import os, sys
m = sys.argv[1]
with open(m + '/new.bin', 'wb') as f:
    f.write(os.urandom(3 * 65536 + 123))
    f.flush(); os.fsync(f.fileno())
" $MNT
cp $MNT/new.bin /tmp/lrt/new.orig
rm $MNT/del.bin
dd if=/dev/urandom of=$MNT/grow.txt bs=65536 count=5 2>/dev/null
cp $MNT/grow.txt /tmp/lrt/grow.orig
mkdir $MNT/newdir
mv $MNT/olddir $MNT/renamed
echo doc > $MNT/newdir/doc.tmp
mv $MNT/newdir/doc.tmp $MNT/newdir/doc
fsync_dir $MNT/newdir
ln -s new.bin $MNT/newlink
[ -s $CONTENT.log ] \
    && pass "crash: changes are in the intent log while mounted" \
    || fail "crash" "no intent log"
crash_fs

> /tmp/lrt/liveraid.log
mount_two
grep -q "last shutdown was not clean" /tmp/lrt/liveraid.log \
    && pass "crash: the next mount reports the unclean shutdown" \
    || fail "crash" "no unclean-shutdown message"
cmp -s $MNT/new.bin /tmp/lrt/new.orig \
    && pass "crash: a file created and fsynced after the last save is there" \
    || fail "crash" "new.bin missing or different: $(ls -la $MNT 2>&1 | tr '\n' ';')"
[ ! -e $MNT/del.bin ] \
    && pass "crash: a deleted file stays deleted" \
    || fail "crash" "del.bin is back"
cmp -s $MNT/grow.txt /tmp/lrt/grow.orig \
    && pass "crash: a file that grew has its real size" \
    || fail "crash" "grow.txt is $(stat -c %s $MNT/grow.txt 2>&1) bytes"
[ -d $MNT/newdir ] && [ "$(cat $MNT/newdir/doc 2>/dev/null)" = "doc" ] && [ ! -e $MNT/newdir/doc.tmp ] \
    && pass "crash: a file renamed into place keeps its new name" \
    || fail "crash" "newdir: $(ls $MNT/newdir 2>&1 | tr '\n' ' ')"
[ "$(cat $MNT/renamed/x.txt 2>/dev/null)" = "x" ] && [ ! -e $MNT/olddir ] \
    && pass "crash: a renamed directory keeps its new name" \
    || fail "crash" "after dir rename: $(ls $MNT | tr '\n' ' ')"
[ "$(readlink $MNT/newlink 2>/dev/null)" = "new.bin" ] \
    && pass "crash: a symlink made after the last save is there" \
    || fail "crash" "newlink missing"

# Parity follows: everything touched was marked dirty, so after a flush a
# scrub is clean and files on a missing drive recover.
flush_parity $MNT/old.bin
scrub_result=$(ctrl_cmd scrub)
echo "  scrub after recovery: $scrub_result"
echo "$scrub_result" | grep -q "^done [0-9]* 0 errors=0$" \
    && pass "crash: parity matches after recovery and a flush" \
    || fail "crash" "scrub said '$scrub_result'"
realn=$(ls /tmp/lrt/d*/new.bin); realg=$(ls /tmp/lrt/d*/grow.txt)
mv $realn /tmp/lrt/new.gone
cmp -s $MNT/new.bin /tmp/lrt/new.orig \
    && pass "crash: the recovered file can be rebuilt from parity" \
    || fail "crash" "new.bin does not recover from parity"
mv /tmp/lrt/new.gone $realn
mv $realg /tmp/lrt/grow.gone
cmp -s $MNT/grow.txt /tmp/lrt/grow.orig \
    && pass "crash: the grown file can be rebuilt from parity at its full size" \
    || fail "crash" "grow.txt does not recover from parity"
mv /tmp/lrt/grow.gone $realg
unmount_fs
[ ! -e $CONTENT.log ] \
    && pass "crash: the log is gone after the next clean unmount" \
    || fail "crash" "intent log left behind"
> /tmp/lrt/liveraid.log
mount_two
! grep -q "not clean" /tmp/lrt/liveraid.log && cmp -s $MNT/new.bin /tmp/lrt/new.orig \
    && pass "crash: the mount after that is clean and has the same files" \
    || fail "crash" "second mount: $(grep -i clean /tmp/lrt/liveraid.log)"

# A rebuild leaves files that are present alone unless told otherwise.
out=$(ctrl_cmd "rebuild d1")
echo "$out" | grep -q "^done 0 0 skipped=" \
    && pass "rebuild: files that are present are skipped by default" \
    || fail "rebuild" "plain rebuild said '$out'"
unmount_fs
rm -f /tmp/lrt/new.orig /tmp/lrt/grow.orig

# ===================================================================
echo ""
echo "=== Read: a real file that has lost its tail is completed from parity ==="
wipe_data
mount_two
dd if=/dev/urandom of=$MNT/A bs=65536 count=3 2>/dev/null
dd if=/dev/urandom of=$MNT/B bs=65536 count=3 2>/dev/null
cp $MNT/A /tmp/lrt/A.orig
flush_parity $MNT/B
unmount_fs
mount_two                                     # nothing of A in the page cache
realA=$(ls /tmp/lrt/d*/A)
# Cut the backing file once the kernel knows the size, and read at once:
# within its attribute cache time the kernel still asks for the whole range,
# and the daemon finds that the file ends early.  A short count from the
# daemon would reach the reader as end of file or as zeros.
python3 -c "
import os, sys
mnt, real, orig = sys.argv[1:4]
want = open(orig, 'rb').read()
fd = os.open(mnt, os.O_RDONLY)
assert os.fstat(fd).st_size == len(want)
os.truncate(real, 65536 + 1000)
got = b''
while len(got) < len(want):
    chunk = os.pread(fd, len(want) - len(got), len(got))
    if not chunk:
        break
    got += chunk
os.close(fd)
sys.exit(0 if got == want else 1)
" $MNT/A $realA /tmp/lrt/A.orig \
    && pass "short file: the missing tail is read from parity" \
    || fail "short file" "read did not return the original contents"
[ "$(stat -c %s $realA)" = "66536" ] \
    && pass "short file: the backing file really was short" \
    || fail "short file" "backing file is $(stat -c %s $realA) bytes"
unmount_fs
rm -f /tmp/lrt/A.orig

# ===================================================================
echo ""
echo "=== Identity: drive markers, parity headers, mountpoint and modes ==="
wipe_data

out=$($BIN -c /tmp/lrt/two.conf --help 2>&1) && rc=0 || rc=$?
[ "$rc" = "0" ] && echo "$out" | grep -q "^Usage:" && [ ! -e $CONTENT.lock ] && [ ! -e $CONTENT ] \
    && pass "help: answered without touching the array" \
    || fail "help" "rc=$rc, files: $(ls /tmp/lrt/content | tr '\n' ' ')"

# No mountpoint on the command line: the config's.  The daemon runs with a
# strict umask of its own, which must not narrow the caller's modes.
(umask 077; exec $BIN -c /tmp/lrt/two.conf -f >>/tmp/lrt/liveraid.log 2>&1) &
sleep 1.5
is_mounted \
    && pass "mountpoint: taken from the config when none is given" \
    || { echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1; }
grep -q "^name: d1$" /tmp/lrt/d1/.liveraid-drive && grep -q "^name: d2$" /tmp/lrt/d2/.liveraid-drive \
    && [ "$(grep '^array: ' /tmp/lrt/d1/.liveraid-drive)" = "$(grep '^array: ' /tmp/lrt/d2/.liveraid-drive)" ] \
    && pass "markers: written on new drives" \
    || fail "markers" "d1: $(cat /tmp/lrt/d1/.liveraid-drive 2>&1 | tr '\n' ' ')"
[ "$(stat -c %a /tmp/lrt/parity1/liveraid.parity)" = "600" ] \
    && [ "$(stat -c %a $CONTENT.ctrl)" = "600" ] \
    && [ "$(head -c 16 /tmp/lrt/parity1/liveraid.parity)" = "liveraid parity" ] \
    && pass "modes: parity file and control socket are owner-only; parity has a header" \
    || fail "modes" "parity $(stat -c %a /tmp/lrt/parity1/liveraid.parity), socket $(stat -c %a $CONTENT.ctrl)"
(umask 002; echo g > $MNT/group.txt; mkdir $MNT/groupdir)
[ "$(stat -c %a $MNT/group.txt)" = "664" ] && [ "$(stat -c %a $MNT/groupdir)" = "775" ] \
    && pass "modes: the caller's umask is applied, and only once" \
    || fail "modes" "file $(stat -c %a $MNT/group.txt), dir $(stat -c %a $MNT/groupdir) (want 664, 775)"
dd if=/dev/urandom of=$MNT/m1.bin bs=65536 count=2 2>/dev/null
dd if=/dev/urandom of=$MNT/m2.bin bs=65536 count=2 2>/dev/null
cp $MNT/m1.bin /tmp/lrt/m1.orig
flush_parity $MNT/m2.bin
unmount_fs
drv1=$(basename $(dirname $(ls /tmp/lrt/d*/m1.bin)))
drv2=$([ "$drv1" = "d1" ] && echo d2 || echo d1)

# As mount.fuse3 runs it for an fstab line of type fuse.liveraid:
# `liveraid CONFIG MOUNTPOINT -o OPTIONS`, with no -c.
$BIN /tmp/lrt/two.conf $MNT -f -o noatime >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
is_mounted && cmp -s $MNT/m1.bin /tmp/lrt/m1.orig \
    && pass "mount.fuse3 form: CONFIG MOUNTPOINT with no -c mounts the array" \
    || fail "mount.fuse3 form" "$(tail -3 /tmp/lrt/liveraid.log)"
unmount_fs

# Two disks mounted at each other's places.
sed 's|^data d1 /tmp/lrt/d1$|data d1 /tmp/lrt/d2|; t; s|^data d2 /tmp/lrt/d2$|data d2 /tmp/lrt/d1|' \
    /tmp/lrt/two.conf > /tmp/lrt/swapdirs.conf
out=$(try_mount /tmp/lrt/swapdirs.conf) && rc=0 || rc=$?
[ "$rc" != "0" ] && echo "$out" | grep -q "holds the marker of drive" \
    && pass "markers: drives at each other's places refuse the mount" \
    || fail "markers" "rc=$rc out: $(echo "$out" | tr '\n' ';')"

# A mountpoint inside a data directory.
mkdir -p /tmp/lrt/$drv2/inner
out=$(timeout 10 $BIN -c /tmp/lrt/two.conf -f /tmp/lrt/$drv2/inner 2>&1) && rc=0 || rc=$?
rmdir /tmp/lrt/$drv2/inner
[ "$rc" != "0" ] && echo "$out" | grep -q "must not contain each other" \
    && pass "mountpoint: one inside a data directory is refused" \
    || fail "mountpoint" "rc=$rc out: $(echo "$out" | tr '\n' ';')"

# m1's disk is not mounted: the directory underneath is empty but for a
# stale copy.  The drive is treated as missing: m1 is read through parity,
# not from the stale copy, and new files go elsewhere.
mv /tmp/lrt/$drv1 /tmp/lrt/$drv1.away
mkdir /tmp/lrt/$drv1
echo stale > /tmp/lrt/$drv1/m1.bin
> /tmp/lrt/liveraid.log
mount_two
grep -q "holds no liveraid marker" /tmp/lrt/liveraid.log && cmp -s $MNT/m1.bin /tmp/lrt/m1.orig \
    && pass "markers: an unmounted drive is read through parity, not from what is underneath" \
    || fail "markers" "log: $(grep -i marker /tmp/lrt/liveraid.log | tr '\n' ';')"
touch $MNT/new1 $MNT/new2
[ -e /tmp/lrt/$drv2/new1 ] && [ -e /tmp/lrt/$drv2/new2 ] && [ ! -e /tmp/lrt/$drv1/.liveraid-drive ] \
    && pass "markers: nothing new is put on a missing drive, and it is not marked" \
    || fail "markers" "new files: $(ls /tmp/lrt/d1 /tmp/lrt/d2 | tr '\n' ' ')"

# Rebuilding onto it: a plain directory without a marker needs "init".
out=$(ctrl_cmd "rebuild-overwrite $drv1")
echo "$out" | grep -q "^error refusing to write to drive '$drv1'.*not a mount point" \
    && pass "rebuild: an unmarked plain directory is refused" \
    || fail "rebuild" "said '$out'"
out=$(ctrl_cmd "rebuild-overwrite $drv1 init")
echo "$out" | grep -q "^done [1-9][0-9]* 0 " && cmp -s /tmp/lrt/$drv1/m1.bin /tmp/lrt/m1.orig \
    && grep -q "^name: $drv1$" /tmp/lrt/$drv1/.liveraid-drive \
    && ! ls -A /tmp/lrt/$drv1 | grep -q '^\.lr-rebuild\.' \
    && pass "rebuild: with init the drive is marked and rebuilt" \
    || fail "rebuild" "said '$out'"
grep -q "drive '$drv1' .* is back" /tmp/lrt/liveraid.log && cmp -s $MNT/m1.bin /tmp/lrt/m1.orig \
    && pass "rebuild: the rebuilt drive is taken back into use" \
    || fail "rebuild" "log: $(grep -i "$drv1" /tmp/lrt/liveraid.log | tail -3 | tr '\n' ';')"
unmount_fs
rm -rf /tmp/lrt/$drv1.away

# Parity files exchanged.
sed 's|^parity 1 .*|&\nparity 2 /tmp/lrt/parity2/liveraid.parity|' /tmp/lrt/two.conf > /tmp/lrt/twolev.conf
> /tmp/lrt/liveraid.log
$BIN -c /tmp/lrt/twolev.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
wait_log "parity level(s) 2 written in full and in use" || true
unmount_fs
sed 's|^parity 1 /tmp/lrt/parity1/|parity 1 /tmp/lrt/parityX/|; s|^parity 2 /tmp/lrt/parity2/|parity 2 /tmp/lrt/parity1/|; s|/tmp/lrt/parityX/|/tmp/lrt/parity2/|' \
    /tmp/lrt/twolev.conf > /tmp/lrt/swappar.conf
out=$(try_mount /tmp/lrt/swappar.conf) && rc=0 || rc=$?
[ "$rc" != "0" ] && echo "$out" | grep -q "holds parity level . of this array but is configured as level" \
    && pass "parity: exchanged parity files refuse the mount" \
    || fail "parity" "rc=$rc out: $(echo "$out" | tr '\n' ';')"

# Bitmap copies beside every content file.
sed 's|^content .*|&\ncontent /tmp/lrt/parity2/liveraid.content2|' /tmp/lrt/twolev.conf > /tmp/lrt/twobm.conf
> /tmp/lrt/liveraid.log
$BIN -c /tmp/lrt/twobm.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
unmount_fs
bitmap_clean $CONTENT.bitmap && bitmap_clean /tmp/lrt/parity2/liveraid.content2.bitmap \
    && pass "bitmap: a copy is kept beside every content file" \
    || fail "bitmap" "$(ls -l /tmp/lrt/content /tmp/lrt/parity2 | tr '\n' ';')"
rm -f $CONTENT.bitmap
> /tmp/lrt/liveraid.log
$BIN -c /tmp/lrt/twobm.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
unmount_fs
! grep -q "recomputed" /tmp/lrt/liveraid.log \
    && pass "bitmap: one copy is enough" \
    || fail "bitmap" "log: $(grep -i bitmap /tmp/lrt/liveraid.log | tr '\n' ';')"
rm -f $CONTENT.bitmap /tmp/lrt/parity2/liveraid.content2.bitmap
> /tmp/lrt/liveraid.log
$BIN -c /tmp/lrt/twobm.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
grep -q "no bitmap file was found" /tmp/lrt/liveraid.log \
    && wait_log "written in full and in use" \
    && pass "bitmap: none at all on an array with data recomputes all parity" \
    || fail "bitmap" "log: $(grep -i 'bitmap\|parity level' /tmp/lrt/liveraid.log | tr '\n' ';')"
unmount_fs
rm -f /tmp/lrt/m1.orig /tmp/lrt/swapdirs.conf /tmp/lrt/twolev.conf /tmp/lrt/swappar.conf \
      /tmp/lrt/twobm.conf /tmp/lrt/parity2/liveraid.content2*

# ===================================================================
echo ""
echo "=== Namespace: strays, import, reserved names, missing drives, modes ==="
wipe_data
cat > /tmp/lrt/one.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/d1/meta/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
CONFEOF
ONECONTENT=/tmp/lrt/d1/meta/liveraid.content
mkdir -p /tmp/lrt/d1/meta
one_ctrl() {
    python3 -c "
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect('$ONECONTENT.ctrl')
s.sendall(sys.argv[1].encode() + b'\n')
data = b''
while True:
    chunk = s.recv(4096)
    if not chunk: break
    data += chunk
print(data.decode().strip().splitlines()[-1])
" "$1"
}
mount_one() {
    $BIN -c /tmp/lrt/one.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
    sleep 1.5
    if ! is_mounted; then
        echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
    fi
}

# A drive that joins with data on it: the data is adopted, with parity.
dd if=/dev/urandom of=/tmp/lrt/d1/pre.bin bs=65536 count=3 2>/dev/null
mkdir -p /tmp/lrt/d1/pdir; echo inside > /tmp/lrt/d1/pdir/in.txt
ln -s pre.bin /tmp/lrt/d1/prelink
cp /tmp/lrt/d1/pre.bin /tmp/lrt/pre.orig
mount_one
cmp -s $MNT/pre.bin /tmp/lrt/pre.orig && [ "$(cat $MNT/pdir/in.txt)" = "inside" ] \
    && [ "$(readlink $MNT/prelink)" = "pre.bin" ] && [ ! -L /tmp/lrt/d1/prelink ] \
    && grep -q "adopted 2 file(s) and 1 symlink(s)" /tmp/lrt/liveraid.log \
    && pass "import: a new drive's files and symlinks are adopted" \
    || fail "import" "log: $(grep -i adopt /tmp/lrt/liveraid.log | tr '\n' ';')"
flush_parity $MNT/pre.bin
scrub_result=$(one_ctrl scrub)
echo "$scrub_result" | grep -q "^done [1-9][0-9]* 0 errors=0" \
    && pass "import: adopted files get parity" \
    || fail "import" "scrub said '$scrub_result'"

# liveraid's own files inside the data directory are not part of the array.
# (touch and mkdir print EPERM as "Permission denied": ask for the errno)
out=$(python3 -c "
import os, errno
r = []
for op in (lambda: os.open('$MNT/meta/liveraid.content.tmp', os.O_CREAT | os.O_WRONLY, 0o644),
           lambda: os.mkdir('$MNT/.liveraid-drive'),
           lambda: os.symlink('x', '$MNT/meta/liveraid.content.bitmap')):
    try:
        op(); r.append('ok')
    except OSError as e:
        r.append(errno.errorcode[e.errno])
print(' '.join(r))
")
[ "$out" = "EPERM EPERM EPERM" ] && ! ls -A $MNT/meta | grep -q . \
    && pass "reserved: the content file's names and the marker cannot be created" \
    || fail "reserved" "create/mkdir/symlink: $out; meta: $(ls -A $MNT/meta | tr '\n' ' ')"

# A stray real file where a new file is created: adopted, never clobbered
# unannounced, and an exclusive create says it exists.
printf 'old' > /tmp/lrt/d1/stray.txt
out=$(python3 -c "
import os, errno
try:
    os.open('$MNT/stray.txt', os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
    print('created')
except OSError as e:
    print(errno.errorcode[e.errno])
")
[ "$out" = "EEXIST" ] && [ "$(cat $MNT/stray.txt)" = "old" ] \
    && pass "create: an exclusive create over a stray says EEXIST and adopts it" \
    || fail "create" "said $out, reads '$(cat $MNT/stray.txt 2>&1)'"
printf 'old2' > /tmp/lrt/d1/stray2.txt
echo new > $MNT/stray2.txt
[ "$(cat $MNT/stray2.txt)" = "new" ] && [ "$(cat /tmp/lrt/d1/stray2.txt)" = "new" ] \
    && pass "create: a plain create over a stray truncates the adopted file" \
    || fail "create" "reads '$(cat $MNT/stray2.txt 2>&1)'"

# A directory with something the content file does not know in it: rmdir
# says so, and makes it visible so it can be removed.
mkdir $MNT/rd
echo hidden > /tmp/lrt/d1/rd/hidden.txt
out=$(rmdir $MNT/rd 2>&1) && rc=0 || rc=$?
[ "$rc" != "0" ] && [ "$(cat $MNT/rd/hidden.txt 2>&1)" = "hidden" ] \
    && rm $MNT/rd/hidden.txt && rmdir $MNT/rd && [ ! -e /tmp/lrt/d1/rd ] \
    && pass "rmdir: untracked contents are adopted, then can be removed" \
    || fail "rmdir" "rc=$rc out=$out; ls: $(ls -A /tmp/lrt/d1/rd 2>&1 | tr '\n' ' ')"

# The import command.
mkdir -p /tmp/lrt/d1/imp
echo a > /tmp/lrt/d1/imp/a.txt
ln -s a.txt /tmp/lrt/d1/imp/l
mkfifo /tmp/lrt/d1/imp/fifo
out=$(one_ctrl "import /imp")
[ "$out" = "done 1 1 skipped=1" ] && [ "$(cat $MNT/imp/a.txt)" = "a" ] \
    && [ "$(readlink $MNT/imp/l)" = "a.txt" ] && [ ! -L /tmp/lrt/d1/imp/l ] \
    && pass "import: the control command adopts files and symlinks, skips the rest" \
    || fail "import" "said '$out'"
out=$(one_ctrl "import")
[ "$out" = "done 0 0 skipped=1" ] \
    && pass "import: adopted files are not adopted again" \
    || fail "import" "second run said '$out'"
rm -f /tmp/lrt/d1/imp/fifo

# Modes: what is asked for is reported and enforced by the kernel; the real
# file stays readable to liveraid, so parity keeps up.
dd if=/dev/urandom of=$MNT/locked.bin bs=65536 count=2 2>/dev/null
chmod 000 $MNT/locked.bin
[ "$(stat -c %a $MNT/locked.bin)" = "0" ] && [ "$(stat -c %a /tmp/lrt/d1/locked.bin)" = "600" ] \
    && pass "modes: chmod 000 is reported as such; the real file stays 600" \
    || fail "modes" "mount $(stat -c %a $MNT/locked.bin), real $(stat -c %a /tmp/lrt/d1/locked.bin)"
flush_parity $MNT/pre.bin
scrub_result=$(one_ctrl scrub)
echo "$scrub_result" | grep -q "^done [1-9][0-9]* 0 errors=0" \
    && pass "modes: parity covers a file its owner cannot read" \
    || fail "modes" "scrub said '$scrub_result'"
chmod 644 $MNT/locked.bin

# Directory times: a directory's mtime moves when its contents change.
mkdir $MNT/td
touch -d '2001-01-01' $MNT/td
touch $MNT/td/newfile
[ "$(stat -c %Y $MNT/td)" -gt 1000000000 ] && [ "$(stat -c %Y $MNT/td)" -gt "$(date -d 2002-01-01 +%s)" ] \
    && pass "dirs: creating a file moves its directory's mtime" \
    || fail "dirs" "mtime $(stat -c %y $MNT/td)"

# O_DIRECT through the mount.
out=$(python3 -c "
import os, mmap
fd = os.open('$MNT/direct.bin', os.O_CREAT | os.O_RDWR | os.O_DIRECT, 0o644)
buf = mmap.mmap(-1, 65536)
buf.write(b'D' * 65536)
os.write(fd, buf)
os.lseek(fd, 0, 0)
rb = mmap.mmap(-1, 65536)
n = os.readv(fd, [rb])
os.close(fd)
print(n, rb[:4].decode())
" 2>&1)
[ "$out" = "65536 DDDD" ] \
    && pass "O_DIRECT: writes and reads work" \
    || fail "O_DIRECT" "$out"

# After a crash, files that reached the drive but not the content file are
# adopted.
cp $MNT/pre.bin /tmp/lrt/pre.orig
crash_fs
echo late > /tmp/lrt/d1/late.txt
> /tmp/lrt/liveraid.log
mount_one
[ "$(cat $MNT/late.txt 2>&1)" = "late" ] && ! ls -A $MNT/meta | grep -q . \
    && grep -q "adopted" /tmp/lrt/liveraid.log \
    && pass "import: after an unclean shutdown untracked files are adopted, liveraid's own are not" \
    || fail "import" "late: $(cat $MNT/late.txt 2>&1); meta: $(ls -A $MNT/meta | tr '\n' ' ')"
unmount_fs
rm -rf /tmp/lrt/d1/meta /tmp/lrt/pre.orig /tmp/lrt/one.conf
wipe_data

# A missing drive: nothing on it can be changed, and a directory whose only
# copy was on it is still there, and comes back with a rebuild.
mount_two
mkdir $MNT/only1 $MNT/only2
dd if=/dev/urandom of=$MNT/f1.bin bs=65536 count=2 2>/dev/null
dd if=/dev/urandom of=$MNT/f2.bin bs=65536 count=2 2>/dev/null
flush_parity $MNT/f2.bin
unmount_fs
drvA=$(basename $(dirname $(ls /tmp/lrt/d*/f1.bin)))
onlyA=$(ls -d /tmp/lrt/$drvA/only* | head -1); onlyA=$(basename $onlyA)
mv /tmp/lrt/$drvA /tmp/lrt/$drvA.away
mkdir /tmp/lrt/$drvA
> /tmp/lrt/liveraid.log
mount_two
r1=$(rm $MNT/f1.bin 2>&1) && rc1=0 || rc1=$?
r2=$(chmod 600 $MNT/f1.bin 2>&1) && rc2=0 || rc2=$?
r3=$(sh -c "echo x >> $MNT/f1.bin" 2>&1) && rc3=0 || rc3=$?
r4=$(mv $MNT/f1.bin $MNT/f1.moved 2>&1) && rc4=0 || rc4=$?
[ "$rc1" != "0" ] && [ "$rc2" != "0" ] && [ "$rc3" != "0" ] && [ "$rc4" != "0" ] \
    && echo "$r1$r2$r3$r4" | grep -q "Read-only file system" && [ -e $MNT/f1.bin ] \
    && pass "missing drive: its files cannot be removed, changed or renamed" \
    || fail "missing drive" "rm: $r1; chmod: $r2; append: $r3; mv: $r4"
[ -d $MNT/$onlyA ] && ls $MNT | grep -qx "$onlyA" \
    && out=$(mkdir $MNT/$onlyA 2>&1; true) && echo "$out" | grep -q "File exists" \
    && pass "dirs: a directory whose only copy is on a missing drive is still there" \
    || fail "dirs" "ls: $(ls $MNT | tr '\n' ' '); mkdir: $out"
out=$(ctrl_cmd "rebuild $drvA init")
echo "$out" | grep -q "^done 1 0 " && [ -d /tmp/lrt/$drvA/$onlyA ] && cmp -s $MNT/f1.bin /tmp/lrt/$drvA.away/f1.bin \
    && pass "rebuild: files and directories that only it had come back" \
    || fail "rebuild" "said '$out'; $(ls -A /tmp/lrt/$drvA | tr '\n' ' ')"
unmount_fs
rm -rf /tmp/lrt/$drvA.away

# ===================================================================
echo ""
echo "=== Positions: growth in place, files too large, sparse data ==="
wipe_data
cat > /tmp/lrt/pos.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
CONFEOF
mount_pos() {
    $BIN -c /tmp/lrt/pos.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
    sleep 1.5
    if ! is_mounted; then
        echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
    fi
}
# Positions: x 0-3, a 4-5, b 6-7, c 8-9.  With x and b gone, a grows into
# b's old positions and stays where it is, rather than moving to 0.
mount_pos
for f in x:4 a:2 b:2 c:2; do
    dd if=/dev/urandom of=$MNT/${f%:*}.bin bs=65536 count=${f#*:} 2>/dev/null
    flush_parity $MNT/${f%:*}.bin
done
rm $MNT/x.bin $MNT/b.bin
dd if=/dev/urandom bs=65536 count=1 2>/dev/null >> $MNT/a.bin
cp $MNT/a.bin /tmp/lrt/a.orig
flush_parity $MNT/a.bin
scrub_result=$(ctrl_cmd scrub)
unmount_fs
grep -q '^file|d1|/a.bin|196608|4|3|' $CONTENT \
    && echo "$scrub_result" | grep -q "^done [1-9][0-9]* 0 errors=0" \
    && pass "growth: a file grows into the free positions after it, in place" \
    || fail "growth" "record: $(grep '/a.bin' $CONTENT); scrub: $scrub_result"
mv /tmp/lrt/d1/a.bin /tmp/lrt/a.gone
mount_pos
cmp -s $MNT/a.bin /tmp/lrt/a.orig \
    && pass "growth: the grown file recovers from parity" \
    || fail "growth" "a.bin read through parity differs"
unmount_fs
mv /tmp/lrt/a.gone /tmp/lrt/d1/a.bin

# A size the positions cannot cover (2^32 blocks) is refused, and nothing
# changes.
mount_pos
out=$(python3 -c "
import os, errno
r = []
try:
    os.truncate('$MNT/c.bin', 1 << 48); r.append('ok')
except OSError as e:
    r.append(errno.errorcode[e.errno])
fd = os.open('$MNT/c.bin', os.O_WRONLY)
try:
    os.pwrite(fd, b'x', 1 << 48); r.append('ok')
except OSError as e:
    r.append(errno.errorcode[e.errno])
os.close(fd)
print(' '.join(r))
")
[ "$out" = "EFBIG EFBIG" ] && [ "$(stat -c %s $MNT/c.bin)" = "131072" ] \
    && [ "$(stat -c %s /tmp/lrt/d1/c.bin)" = "131072" ] \
    && pass "large: truncate and write past what positions cover say EFBIG and change nothing" \
    || fail "large" "said '$out', size $(stat -c %s $MNT/c.bin), real $(stat -c %s /tmp/lrt/d1/c.bin)"

# Sparse data: positions holding only holes get parity that is a hole too.
unmount_fs
wipe_data
mount_pos
truncate -s 8M $MNT/sparse.bin
flush_parity $MNT/sparse.bin
psize=$(stat -c %s /tmp/lrt/parity1/liveraid.parity)
pused=$(( $(stat -c %b /tmp/lrt/parity1/liveraid.parity) * 512 ))
scrub_result=$(ctrl_cmd scrub)
[ "$psize" -ge $((PHDR + 8388608)) ] && [ "$pused" -lt 2097152 ] \
    && echo "$scrub_result" | grep -q "^done 128 0 errors=0" \
    && pass "sparse: parity for holes takes no space, and scrubs clean" \
    || fail "sparse" "parity size $psize, using $pused bytes; scrub: $scrub_result"
unmount_fs
rm -f /tmp/lrt/pos.conf /tmp/lrt/a.orig

# ===================================================================
echo ""
echo "=== Journal: in-place writes across a crash, status, exit status ==="
wipe_data
cat > /tmp/lrt/jrn.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
CONFEOF
mount_jrn() {
    $BIN -c /tmp/lrt/jrn.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
    jrn_pid=$!
    sleep 1.5
    if ! is_mounted; then
        echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
    fi
}
# Unmount; the daemon's exit status goes to $jrn_rc.
unmount_jrn() {
    fusermount3 -u $MNT 2>/dev/null || true
    jrn_rc=0
    wait $jrn_pid || jrn_rc=$?
}

mount_jrn
out=$(ctrl_cmd status)
[ "$out" = "status levels=1 valid=1 parked=- resync=- dirty=0 stale=0 retry_in=0 absent=- hung=- busy=- scrub=0 scrub_pos=- parity_full=0 checksums=on" ] \
    && pass "status: an idle array with every level in use" \
    || fail "status" "said '$out'"

# A on one drive, B on the other, positions 0-3, parity current.
dd if=/dev/urandom of=$MNT/A bs=65536 count=4 2>/dev/null
dd if=/dev/urandom of=$MNT/B bs=65536 count=4 2>/dev/null
flush_parity $MNT/A
flush_parity $MNT/B
realA=/tmp/lrt/d1/A; [ -f $realA ] || realA=/tmp/lrt/d2/A

# Overwrite a block of A in place and kill the daemon at once.  No bitmap
# file is saved in between (bitmap_interval is 300 s): only the intent log
# says that parity at that position is behind.
dd if=/dev/urandom of=$MNT/A bs=65536 count=1 seek=2 conv=notrunc 2>/dev/null
cp $MNT/A /tmp/lrt/A.orig
kill -9 $jrn_pid
wait $jrn_pid 2>/dev/null || true
fusermount3 -u $MNT 2>/dev/null || true
> /tmp/lrt/liveraid.log
mount_jrn
grep -q "[1-9][0-9]* logged range(s) of positions being written" /tmp/lrt/liveraid.log \
    && pass "crash: the in-place write is found in the intent log" \
    || fail "crash" "$(grep 'not clean' /tmp/lrt/liveraid.log || echo 'no unclean-shutdown message')"
flush_parity $MNT/B
scrub_result=$(ctrl_cmd scrub)
[ "$scrub_result" = "done 4 0 errors=0" ] \
    && pass "crash: parity at the overwritten block is recomputed at mount" \
    || fail "crash" "scrub said '$scrub_result'"
mv $realA /tmp/lrt/A.gone
cmp -s $MNT/A /tmp/lrt/A.orig \
    && pass "crash: the overwritten file recovers from parity" \
    || fail "crash" "A read through parity differs"
mv /tmp/lrt/A.gone $realA
unmount_jrn
[ "$jrn_rc" = "0" ] \
    && pass "exit status: 0 after a clean unmount" \
    || fail "exit status" "$jrn_rc after a clean unmount"

# A position left stale: reported by status, and by the exit status.
> /tmp/lrt/liveraid.log
mount_jrn
mv $realA /tmp/lrt/A.gone
dd if=/dev/urandom of=$MNT/B bs=65536 count=1 seek=1 conv=notrunc 2>/dev/null
flush_parity $MNT/B
out=$(ctrl_cmd status)
echo "$out" | grep -q " dirty=0 stale=1 retry_in=[1-9][0-9]* " \
    && pass "status: the stale position is reported, with when it is tried again" \
    || fail "status" "said '$out'"
unmount_jrn
[ "$jrn_rc" = "2" ] \
    && grep -q "exiting with status 2: parity is out of date at 1 position" /tmp/lrt/liveraid.log \
    && pass "exit status: 2 when parity is left out of date" \
    || fail "exit status" "$jrn_rc; $(grep 'exiting' /tmp/lrt/liveraid.log || true)"
mv /tmp/lrt/A.gone $realA
rm -f /tmp/lrt/jrn.conf /tmp/lrt/A.orig

# ===================================================================
echo ""
echo "=== Rebuild: a second client, a client that goes, another config, long names ==="
wipe_data
cat > /tmp/lrt/rb.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
CONFEOF
$BIN -c /tmp/lrt/rb.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
rb_pid=$!
sleep 1.5
is_mounted || { echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1; }

# Many files with long names (each reply line is long, so a client that
# does not read soon holds up the rebuild), and one whose name is 250 bytes.
long=$(printf 'L%.0s' $(seq 1 250))
pad=$(printf 'p%.0s' $(seq 1 180))
for i in $(seq 1 600); do head -c 1000 /dev/urandom > $MNT/${pad}_$i; done
head -c 70000 /dev/urandom > $MNT/$long
flush_parity $MNT/$long
mkdir -p /tmp/lrt/rb.save
ls /tmp/lrt/d1 | grep -v '^\.' > /tmp/lrt/rb.list
n_d1=$(wc -l < /tmp/lrt/rb.list)
longdrv=d1; [ -f /tmp/lrt/d2/$long ] && longdrv=d2
while read -r f; do mv "/tmp/lrt/d1/$f" /tmp/lrt/rb.save/; done < /tmp/lrt/rb.list

# Client A asks for a rebuild of d1 and reads nothing: the rebuild stalls
# on its replies and keeps the server's long-command slot.
python3 -c "
import socket, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
s.connect('/tmp/lrt/content/liveraid.content.ctrl')
s.sendall(b'rebuild d1\n')
time.sleep(60)
" &
client_a=$!
sleep 2
st=$(ctrl_cmd status)
busy=$(ctrl_cmd scrub)
echo "$st" | grep -q '^status levels=1 ' \
    && [ "$busy" = "error busy: a rebuild of drive d1 is running" ] \
    && pass "rebuild: status answers during a rebuild, a second long command is refused" \
    || fail "busy" "status '$st', scrub '$busy'"

# A goes away: its rebuild stops, leaves no temporary file, and the slot is
# free again.  A second rebuild finishes the job.
kill $client_a; wait $client_a 2>/dev/null || true
sleep 1
first=$(ls /tmp/lrt/d1 | grep -vc '^\.' || true)
out=$(ctrl_cmd "rebuild d1")
done_n=$(echo "$out" | sed -n 's/^done \([0-9]*\) 0 skipped=\([0-9]*\)$/\1 \2/p')
read -r got skipped <<< "${done_n:-x x}"
ok=1
while read -r f; do cmp -s "/tmp/lrt/d1/$f" "/tmp/lrt/rb.save/$f" || ok=0; done < /tmp/lrt/rb.list
[ -n "$done_n" ] && [ "$first" -gt 0 ] && [ "$first" -lt "$n_d1" ] \
    && [ "$skipped" = "$first" ] && [ $(( got + skipped )) = "$n_d1" ] && [ "$ok" = 1 ] \
    && ! ls -A /tmp/lrt/d1 | grep -q '^\.lr-rebuild\.' \
    && pass "rebuild: a client that goes away stops its rebuild; the next one finishes it ($first of $n_d1, then $got)" \
    || fail "cancel" "first pass left $first of $n_d1; second said '$out'; files match: $ok"

# A config that has the drive elsewhere: refused, nothing written there.
mkdir -p /tmp/lrt/d3
sed 's|^data d1 /tmp/lrt/d1$|data d1 /tmp/lrt/d3|' /tmp/lrt/rb.conf > /tmp/lrt/rb2.conf
rb_rc=0
out=$($BIN rebuild -c /tmp/lrt/rb2.conf -d d1 2>&1) || rb_rc=$?
[ "$rb_rc" = 1 ] && echo "$out" | grep -q "^error drive 'd1' is at /tmp/lrt/d1/\? in the mounted array, not at /tmp/lrt/d3" \
    && [ -z "$(ls -A /tmp/lrt/d3)" ] \
    && pass "rebuild: refused when the config has the drive at another directory" \
    || fail "moved drive" "rc $rb_rc: $out"

# A 250-byte name is rebuilt, live and offline; so is a sparse file, which
# comes back sparse (4 MiB long, one 64 KiB block of data, the last block
# a hole).
truncate -s 4M $MNT/sparse
printf 'data' | dd of=$MNT/sparse bs=1 seek=1000000 conv=notrunc 2>/dev/null
flush_parity $MNT/sparse
sparsedrv=d1; [ -f /tmp/lrt/d2/sparse ] && sparsedrv=d2
cp /tmp/lrt/$sparsedrv/sparse /tmp/lrt/sparse.orig
sparse_ok() {
    local f=/tmp/lrt/$sparsedrv/sparse
    cmp -s $f /tmp/lrt/sparse.orig && [ "$(stat -c %s $f)" = 4194304 ] \
        && [ "$(du -k $f | cut -f1)" -lt 512 ]
}
cp /tmp/lrt/$longdrv/$long /tmp/lrt/long.orig
rm /tmp/lrt/$longdrv/$long
$BIN rebuild -c /tmp/lrt/rb.conf -d $longdrv >/dev/null 2>&1 && cmp -s /tmp/lrt/$longdrv/$long /tmp/lrt/long.orig \
    && pass "rebuild: a file with a 250-byte name (live)" \
    || fail "long name live" "$(tail -3 /tmp/lrt/liveraid.log)"
rm /tmp/lrt/$sparsedrv/sparse
$BIN rebuild -c /tmp/lrt/rb.conf -d $sparsedrv >/dev/null 2>&1 && sparse_ok \
    && pass "rebuild: a sparse file comes back sparse (live)" \
    || fail "sparse live" "$(du -k /tmp/lrt/$sparsedrv/sparse 2>&1)"
fusermount3 -u $MNT; wait $rb_pid || true
rm /tmp/lrt/$longdrv/$long
out=$($BIN rebuild -c /tmp/lrt/rb.conf -d $longdrv 2>&1) && cmp -s /tmp/lrt/$longdrv/$long /tmp/lrt/long.orig \
    && pass "rebuild: a file with a 250-byte name (offline)" \
    || fail "long name offline" "$out"
rm /tmp/lrt/$sparsedrv/sparse
out=$($BIN rebuild -c /tmp/lrt/rb.conf -d $sparsedrv 2>&1) && sparse_ok \
    && pass "rebuild: a sparse file comes back sparse (offline)" \
    || fail "sparse offline" "$out; $(du -k /tmp/lrt/$sparsedrv/sparse 2>&1)"

# An offline rebuild of an array that has no content file does nothing.
sed 's|liveraid.content$|none.content|' /tmp/lrt/rb.conf > /tmp/lrt/rb3.conf
rb_rc=0
out=$($BIN rebuild -c /tmp/lrt/rb3.conf -d d1 2>&1) || rb_rc=$?
[ "$rb_rc" = 1 ] && echo "$out" | grep -q "has no array ID" \
    && pass "rebuild: refused when there is no content file" \
    || fail "no content" "rc $rb_rc: $out"
rm -rf /tmp/lrt/rb.conf /tmp/lrt/rb2.conf /tmp/lrt/rb3.conf /tmp/lrt/rb.list /tmp/lrt/rb.save \
       /tmp/lrt/long.orig /tmp/lrt/sparse.orig /tmp/lrt/d3 /tmp/lrt/content/none.content*

# ===================================================================
echo ""
echo "=== A drive that hangs: the mount goes on while the drain waits ==="
wipe_data
mount_fs

# Round robin puts hang.a and hang.b on two drives, each at its drive's
# position 0, so parity for that position reads both.
dd if=/dev/urandom of=$MNT/hang.a bs=65536 count=1 2>/dev/null
dd if=/dev/urandom of=$MNT/hang.b bs=65536 count=1 2>/dev/null
flush_parity $MNT/hang.b
a_real=$(ls /tmp/lrt/d[1-4]/hang.a)
cp "$a_real" /tmp/lrt/hang.a.orig

# hang.a's real file becomes a FIFO behind liveraid's back: opening it to
# read waits for a writer, as a read from a hung drive waits.  A second
# name for the FIFO lets the test release the reader later.
rm "$a_real"; mkfifo "$a_real"; ln "$a_real" /tmp/lrt/hang.fifo

# A write to hang.b: the next drain needs hang.a's block as well.
dd if=/dev/urandom of=$MNT/hang.b bs=65536 count=1 conv=notrunc 2>/dev/null
pid=$(lr_pids)
stuck=0
for _ in $(seq 1 100); do
    if grep -qs wait_for_partner /proc/$pid/task/*/wchan; then stuck=1; break; fi
    sleep 0.1
done

# Each of these needs state_lock, for writing or for reading; none may wait
# for the drain.  They run in the background with 5 s each: a request the
# daemon never answers cannot be killed.
waiters=()
finishes() {
    "$@" & local p=$!
    for _ in $(seq 1 50); do
        if ! kill -0 $p 2>/dev/null; then wait $p; return $?; fi
        sleep 0.1
    done
    waiters+=($p)
    return 124
}
ok=1; what=""
finishes touch $MNT/hang.new                                  || { ok=0; what="$what create"; }
finishes dd if=/dev/zero of=$MNT/hang.c bs=65536 count=2 status=none || { ok=0; what="$what write"; }
finishes mv $MNT/hang.new $MNT/hang.moved                     || { ok=0; what="$what rename"; }
finishes stat -c %s $MNT/hang.b                    >/dev/null || { ok=0; what="$what stat"; }
finishes ls $MNT                                   >/dev/null || { ok=0; what="$what readdir"; }
[ "$stuck" = 1 ] && [ "$ok" = 1 ] \
    && pass "hung drive: create, write, rename, stat and readdir go on while the drain waits on it" \
    || fail "hung drive" "drain stuck: $stuck; had to wait:$what"

# The real file back, then the reader released: that read fails (it was a
# FIFO) and the position is left for later.  A write to hang.a makes it
# dirty again, and the drain brings parity up to date.
mv /tmp/lrt/hang.a.orig "$a_real"
timeout 3 sh -c ': > /tmp/lrt/hang.fifo' || true
for p in "${waiters[@]}"; do wait $p || true; done
rm -f /tmp/lrt/hang.fifo
dd if=/dev/urandom of=$MNT/hang.a bs=65536 count=1 conv=notrunc 2>/dev/null
flush_parity $MNT/hang.a
out=$(ctrl_cmd scrub)
echo "$out" | grep -q '^done [0-9]* 0 errors=0$' \
    && pass "hung drive: once it answers, parity is brought up to date" \
    || fail "hung drive recovery" "$out"
unmount_fs

# ===================================================================
echo ""
echo "=== drive_timeout: a hung drive is treated as missing until it answers ==="
wipe_data
mkdir -p /tmp/lrt/d1 /tmp/lrt/d2 /tmp/lrt/d3 /tmp/lrt/d4   # an earlier section removes d3
cp $CONF /tmp/lrt/dt.conf
echo "drive_timeout 2" >> /tmp/lrt/dt.conf
$BIN -c /tmp/lrt/dt.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
dt_pid=$!
sleep 1.5

# Round robin over four drives: dt.1 and dt.5 share a drive.
for i in 1 2 3 4 5; do
    dd if=/dev/urandom of=$MNT/dt.$i bs=65536 count=2 2>/dev/null
done
flush_parity $MNT/dt.5
r1=$(ls /tmp/lrt/d[1-4]/dt.1); r5=$(ls /tmp/lrt/d[1-4]/dt.5)
hung_dir=$(dirname "$r1")
cp "$r1" /tmp/lrt/dt.1.orig; cp "$r5" /tmp/lrt/dt.5.orig

# dt.1's real file becomes a FIFO.  Opening it to write waits for a reader:
# a truncating open of dt.1 does so under the file table lock, as a call
# into a drive that hangs would.
rm "$r1"; mkfifo "$r1"; ln "$r1" /tmp/lrt/dt.fifo
t0=$(date +%s.%N)
( rc=0; sh -c ": > $MNT/dt.1" 2>/tmp/lrt/dt.err || rc=$?; echo $rc > /tmp/lrt/dt.rc ) &
trunc_job=$!
sleep 0.5
touch $MNT/dt.new
t_touch=$(echo "$(date +%s.%N) - $t0" | bc)
for _ in $(seq 1 60); do [ -s /tmp/lrt/dt.rc ] && break; sleep 0.1; done
t_trunc=$(echo "$(date +%s.%N) - $t0" | bc)
grep -q "Input/output error" /tmp/lrt/dt.err \
    && grep -q "drive '.*' did not finish the open of .*dt.1 within 2 s" /tmp/lrt/liveraid.log \
    && [ "$(echo "$t_touch < 5" | bc)" = 1 ] && [ "$(echo "$t_trunc < 5" | bc)" = 1 ] \
    && pass "drive_timeout: a call that hangs under the lock gives up (EIO) after 2 s; a create meanwhile waits at most that long" \
    || fail "drive_timeout give up" "touch ${t_touch}s, truncate ${t_trunc}s: $(cat /tmp/lrt/dt.err 2>/dev/null)"

# While hung: status names the drive; dt.5 (same drive) is read through
# parity; a new file goes elsewhere.
hung_name=$(basename "$hung_dir")
dt_status=$(ctrl_cmd status)
echo "$dt_status" | grep -Eq " absent=([^ ]*,)?$hung_name(,[^ ]*)? hung=$hung_name busy=- " \
    && cmp -s $MNT/dt.5 /tmp/lrt/dt.5.orig \
    && echo x > $MNT/dt.6 && [ ! -e "$hung_dir/dt.6" ] \
    && pass "drive_timeout: while hung, status names it, its files are read through parity and new files go elsewhere" \
    || fail "drive_timeout hung" "$dt_status; $(tail -3 /tmp/lrt/liveraid.log)"

# The drive answers (the FIFO gets a reader): the late open is closed, and
# the drive is used again.
timeout 5 cat /tmp/lrt/dt.fifo >/dev/null || true
wait $trunc_job 2>/dev/null || true
back=0
for _ in $(seq 1 50); do
    if grep -q "answers again" /tmp/lrt/liveraid.log; then back=1; break; fi
    sleep 0.1
done
rm -f "$r1" /tmp/lrt/dt.fifo; mv /tmp/lrt/dt.1.orig "$r1"
[ "$back" = 1 ] && cmp -s $MNT/dt.1 "$r1" \
    && pass "drive_timeout: once the call finishes the drive is back" \
    || fail "drive_timeout back" "$(tail -3 /tmp/lrt/liveraid.log)"

# fsync and unmount while the drain waits on a hung drive: dt.2 and dt.6
# need a block from dt.1's drive, which is a FIFO again.
r1=$(ls /tmp/lrt/d[1-4]/dt.1)
rm "$r1"; mkfifo "$r1"
dd if=/dev/urandom of=$MNT/dt.2 bs=65536 count=2 conv=notrunc 2>/dev/null
t0=$(date +%s.%N)
flush_parity $MNT/dt.2
t_fsync=$(echo "$(date +%s.%N) - $t0" | bc)
fusermount3 -u $MNT
dt_rc=0
for _ in $(seq 1 100); do kill -0 $dt_pid 2>/dev/null || break; sleep 0.1; done
if kill -0 $dt_pid 2>/dev/null; then
    dt_rc=hung
    timeout 3 cat "$r1" >/dev/null || true
fi
wait $dt_pid || dt_rc=$?
[ "$(echo "$t_fsync < 8" | bc)" = 1 ] && [ "$dt_rc" = 2 ] \
    && grep -q "positions" /tmp/lrt/liveraid.log \
    && pass "drive_timeout: fsync and unmount finish while the drain waits on a hung drive (exit 2)" \
    || fail "drive_timeout unmount" "fsync ${t_fsync}s, exit $dt_rc"
rm -f "$r1" /tmp/lrt/dt.conf /tmp/lrt/dt.err /tmp/lrt/dt.rc /tmp/lrt/dt.5.orig

# ===================================================================
echo ""
echo "=== statfs: one filesystem counts once ==="
wipe_data
mkdir -p /tmp/lrt/d1 /tmp/lrt/d2 /tmp/lrt/d3 /tmp/lrt/d4
mount_fs
# All four drive directories are on the filesystem under /tmp/lrt.
mnt_bytes=$(stat -f -c '%b %S' $MNT | awk '{print $1 * $2}')
one_bytes=$(stat -f -c '%b %S' /tmp/lrt/d1 | awk '{print $1 * $2}')
mnt_inodes=$(stat -f -c '%c' $MNT)
one_inodes=$(stat -f -c '%c' /tmp/lrt/d1)
[ "$mnt_bytes" = "$one_bytes" ] && [ "$mnt_inodes" = "$one_inodes" ] \
    && pass "statfs: four drives on one filesystem report it once, inodes included" \
    || fail "statfs" "mount $mnt_bytes bytes $mnt_inodes inodes, filesystem $one_bytes bytes $one_inodes inodes"
unmount_fs

# ===================================================================
echo ""
echo "=== Deletes and shrinks keep parity; rebuild restores metadata ==="
wipe_data
mount_two

# Round-robin over two drives: k1 and k3 on one, k2 and k4 on the other,
# four blocks each (k1, k2 at positions 0-3; k3, k4 at 4-7).
for f in k1 k2 k3 k4; do
    dd if=/dev/urandom of=$MNT/$f.bin bs=65536 count=4 2>/dev/null
done
flush_parity $MNT/k4.bin
cp $MNT/k4.bin /tmp/lrt/k4.orig
k4drv=$(basename $(dirname $(ls /tmp/lrt/d?/k4.bin)))

# A delete, a shrink to a block boundary and one into the middle of a
# block: each frees positions whose parity still describes the old data
# until it is recomputed.
rm $MNT/k1.bin
truncate -s 131072 $MNT/k2.bin
truncate -s 100000 $MNT/k3.bin
flush_parity $MNT/k4.bin
out=$(ctrl_cmd scrub)
echo "  scrub: $out"
echo "$out" | grep -qP "^done [1-9]\d* 0 errors=0$" \
    && pass "deletes and shrinks: parity clean afterwards" \
    || fail "deletes and shrinks" "$out"

# k4's drive lost: its blocks come back from parity, which covers k3's
# shortened last block and the positions k1 and k3 gave up.
mv /tmp/lrt/$k4drv/k4.bin /tmp/lrt/k4.moved
cmp -s $MNT/k4.bin /tmp/lrt/k4.orig \
    && pass "deletes and shrinks: a file beside them reads right through parity" \
    || fail "deletes and shrinks" "degraded read of k4 differs"
mv /tmp/lrt/k4.moved /tmp/lrt/$k4drv/k4.bin

# A rebuild gives the file back its mode and mtime from the record.
chmod 640 $MNT/k4.bin
touch -d "2020-02-02 00:00:00 UTC" $MNT/k4.bin
flush_parity $MNT/k4.bin
rm /tmp/lrt/$k4drv/k4.bin
out=$(ctrl_cmd "rebuild $k4drv")
echo "  rebuild $k4drv: $out"
echo "$out" | grep -qP "^done 1 0 skipped=\d+$" \
    && cmp -s /tmp/lrt/$k4drv/k4.bin /tmp/lrt/k4.orig \
    && [ "$(stat -c '%a %Y' /tmp/lrt/$k4drv/k4.bin)" = "640 1580601600" ] \
    && pass "rebuild: contents, mode and mtime restored" \
    || fail "rebuild metadata" "$out; real file $(stat -c '%a %Y' /tmp/lrt/$k4drv/k4.bin 2>&1)"

# A rebuild straight after a write, with no fsync or wait: the rebuild's
# own flush makes parity current first, or it would refuse the file.
dd if=/dev/urandom of=$MNT/quick.bin bs=65536 count=3 2>/dev/null
cp $MNT/quick.bin /tmp/lrt/quick.orig
qdrv=$(basename $(dirname $(ls /tmp/lrt/d?/quick.bin)))
out=$(ctrl_cmd "rebuild-overwrite $qdrv")
echo "  rebuild-overwrite $qdrv: $out"
echo "$out" | grep -qP "^done [1-9]\d* 0 skipped=0$" \
    && cmp -s /tmp/lrt/$qdrv/quick.bin /tmp/lrt/quick.orig \
    && pass "rebuild: a file written just before is rebuilt (the rebuild flushes first)" \
    || fail "rebuild after write" "$out"

# A directory's mode reaches the backing directory made later on the other
# drive (round-robin puts the two files on different drives).
mkdir $MNT/bd
chmod 750 $MNT/bd
echo 1 > $MNT/bd/one; echo 2 > $MNT/bd/two
[ "$(stat -c %a /tmp/lrt/d1/bd)" = "750" ] && [ "$(stat -c %a /tmp/lrt/d2/bd)" = "750" ] \
    && pass "directories: a new backing directory takes the directory's mode" \
    || fail "backing dir mode" "d1 $(stat -c %a /tmp/lrt/d1/bd 2>&1), d2 $(stat -c %a /tmp/lrt/d2/bd 2>&1)"

# A change of group clears setuid on the real file, and the record follows.
k_gid=$(id -G | tr ' ' '\n' | grep -v "^$(id -g)$" | head -1 || true)
if [ -n "$k_gid" ]; then
    chmod 4755 $MNT/k2.bin
    chgrp "$k_gid" $MNT/k2.bin
fi

# Symlink xattrs in a namespace the kernel passes on (user.* it refuses on
# symlinks itself): liveraid's own symlink branches answer.
ln -s /k4.bin $MNT/klink
if python3 -c "
import errno, os, sys
p = sys.argv[1]
try:
    os.setxattr(p, 'system.lrtest', b'x', follow_symlinks=False)
    sys.exit('setxattr succeeded')
except OSError as e:
    assert e.errno == errno.EOPNOTSUPP, e
try:
    os.getxattr(p, 'system.lrtest', follow_symlinks=False)
    sys.exit('getxattr succeeded')
except OSError as e:
    assert e.errno == errno.ENODATA, e
try:
    os.removexattr(p, 'system.lrtest', follow_symlinks=False)
    sys.exit('removexattr succeeded')
except OSError as e:
    assert e.errno == errno.EOPNOTSUPP, e
" "$MNT/klink" 2>&1 | sed 's/^/  /'; [ "${PIPESTATUS[0]}" = "0" ]; then
    pass "symlink xattr: system.* reaches liveraid: set and remove refused, get finds nothing"
else
    fail "symlink xattr" "(see above)"
fi

# scrub-stop with nothing to stop.
out=$(ctrl_cmd scrub-stop)
[ "$out" = "error no scrub is running" ] \
    && pass "scrub-stop: refused when no scrub runs" \
    || fail "scrub-stop" "$out"
unmount_fs

# The record keeps the mode and mtime set through the mount.
grep -q "^file|[^|]*|/k4.bin|262144|[0-9]*|4|1580601600|0|100640|" /tmp/lrt/content/liveraid.content \
    && pass "file metadata: mode and mtime saved in the record" \
    || fail "file metadata" "$(grep '/k4.bin|' /tmp/lrt/content/liveraid.content)"
if [ -n "$k_gid" ]; then
    grep -q "^file|[^|]*|/k2.bin|.*|100755|[0-9]*|$k_gid|[0-9]*$" /tmp/lrt/content/liveraid.content \
        && pass "chown: the record drops setuid as the real file does" \
        || fail "chown setuid" "$(grep '/k2.bin|' /tmp/lrt/content/liveraid.content)"
else
    skip "chown setuid: no secondary group to change to"
fi
rm -f /tmp/lrt/k4.orig /tmp/lrt/quick.orig

# ===================================================================
echo ""
echo "=== Under load: scrub, repair, degraded read, rebuild, unmount ==="
wipe_data
cat > /tmp/lrt/load.conf << 'CONFEOF'
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
parity 1 /tmp/lrt/parity1/liveraid.parity
parity 2 /tmp/lrt/parity2/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint /tmp/lrt/mount
blocksize 64
placement roundrobin
parity_threads 4
CONFEOF

# Writers: three threads create, overwrite in place, truncate, rename and
# delete files in directories of their own (fsync now and then) until the
# stop file appears, then read every file they kept back through the mount
# and compare it with what they wrote.
cat > /tmp/lrt/load_writers.py << 'PYEOF'
import os, random, sys, threading
mnt, stopfile, outfile = sys.argv[1], sys.argv[2], sys.argv[3]
BS = 65536
lock = threading.Lock()
errors, ops = [], [0]

def write_all(fd, data, off):
    done = 0
    while done < len(data):
        done += os.pwrite(fd, data[done:], off + done)

def churn(tid):
    rnd = random.Random(tid)
    d = os.path.join(mnt, 'w%d' % tid)
    os.mkdir(d)
    files, n = {}, 0
    try:
        while not os.path.exists(stopfile):
            op = rnd.random()
            if op < 0.35 or not files:
                name = 'f%d' % n; n += 1
                data = bytearray(rnd.randbytes(rnd.randint(0, 6 * BS)))
                fd = os.open(os.path.join(d, name),
                             os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
                write_all(fd, data, 0)
                if rnd.random() < 0.5:
                    os.fsync(fd)
                os.close(fd)
                files[name] = data
            elif op < 0.6:
                name = rnd.choice(list(files)); data = files[name]
                off = rnd.randint(0, len(data) + BS)
                chunk = rnd.randbytes(rnd.randint(1, 2 * BS))
                fd = os.open(os.path.join(d, name), os.O_WRONLY)
                write_all(fd, chunk, off)
                if rnd.random() < 0.3:
                    os.fsync(fd)
                os.close(fd)
                if off > len(data):
                    data.extend(bytes(off - len(data)))
                data[off:off + len(chunk)] = chunk
            elif op < 0.75:
                name = rnd.choice(list(files)); data = files[name]
                size = rnd.randint(0, 4 * BS)
                os.truncate(os.path.join(d, name), size)
                if size < len(data):
                    del data[size:]
                else:
                    data.extend(bytes(size - len(data)))
            elif op < 0.88:
                name = rnd.choice(list(files))
                new = 'f%d' % n; n += 1
                os.rename(os.path.join(d, name), os.path.join(d, new))
                files[new] = files.pop(name)
            else:
                name = rnd.choice(list(files))
                os.unlink(os.path.join(d, name))
                del files[name]
            with lock:
                ops[0] += 1
        for name, data in files.items():
            with open(os.path.join(d, name), 'rb') as f:
                got = f.read()
            if got != bytes(data):
                with lock:
                    errors.append('w%d/%s: %d bytes read, %d written, contents differ'
                                  % (tid, name, len(got), len(data)))
    except Exception as e:
        with lock:
            errors.append('w%d: %r' % (tid, e))

ts = [threading.Thread(target=churn, args=(i,)) for i in range(3)]
for t in ts: t.start()
for t in ts: t.join()
with open(outfile, 'w') as f:
    f.write('ops=%d\n' % ops[0])
    for e in errors:
        f.write('ERR %s\n' % e)
PYEOF

$BIN -c /tmp/lrt/load.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
if ! is_mounted; then
    echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1
fi

# Stable files hold positions 0-31 on both drives (round-robin: s1 and s3 on
# d1, s2 and s4 on d2); the writers' files all come after them, so the writes
# never touch the positions the degraded read and the rebuild decode.
for i in 1 2 3 4; do
    head -c 1048576 /dev/urandom > /tmp/lrt/s$i.orig
    cp /tmp/lrt/s$i.orig $MNT/s$i.bin
done
flush_parity $MNT/s4.bin
[ -f /tmp/lrt/d1/s1.bin ] && [ -f /tmp/lrt/d2/s2.bin ] && \
[ -f /tmp/lrt/d1/s3.bin ] && [ -f /tmp/lrt/d2/s4.bin ] \
    && pass "load: four files, two on each drive" \
    || fail "load layout" "d1: $(ls /tmp/lrt/d1 | tr '\n' ' ') d2: $(ls /tmp/lrt/d2 | tr '\n' ' ')"

rm -f /tmp/lrt/load.stop /tmp/lrt/load.out
python3 /tmp/lrt/load_writers.py $MNT /tmp/lrt/load.stop /tmp/lrt/load.out &
load_wpid=$!
sleep 2

out=$(ctrl_cmd scrub)
echo "  scrub under load: $out"
echo "$out" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && pass "load: a scrub while files are written finds no mismatch" \
    || fail "load scrub" "$out"
out=$(ctrl_cmd "scrub repair")
echo "  repair under load: $out"
echo "$out" | grep -qP '^done [1-9]\d* 0 fixed=0 errors=0$' \
    && pass "load: a repair while files are written rewrites nothing" \
    || fail "load repair" "$out"

mv /tmp/lrt/d1/s1.bin /tmp/lrt/s1.away
cmp -s $MNT/s1.bin /tmp/lrt/s1.orig \
    && pass "load: a file whose real file is gone reads right through parity" \
    || fail "load degraded read" "$(cmp $MNT/s1.bin /tmp/lrt/s1.orig 2>&1)"
mv /tmp/lrt/s1.away /tmp/lrt/d1/s1.bin

rm /tmp/lrt/d1/s3.bin
out=$(ctrl_cmd "rebuild d1")
echo "  rebuild d1 under load: $out"
echo "$out" | grep -qP '^done [1-9]\d* 0 skipped=\d+$' \
    && cmp -s /tmp/lrt/d1/s3.bin /tmp/lrt/s3.orig \
    && pass "load: a live rebuild while files are written restores the lost file" \
    || fail "load rebuild" "$out; s3 $(cmp /tmp/lrt/d1/s3.bin /tmp/lrt/s3.orig 2>&1)"

sleep 2
touch /tmp/lrt/load.stop
wait $load_wpid
ops=$(sed -n 's/^ops=//p' /tmp/lrt/load.out 2>/dev/null)
echo "  writers: ${ops:-?} operations"
[ "${ops:-0}" -gt 100 ] && ! grep -q '^ERR' /tmp/lrt/load.out \
    && pass "load: the writers' files read back as written" \
    || fail "load writers" "$(head -5 /tmp/lrt/load.out 2>&1 | tr '\n' ';')"

flush_parity $MNT/s1.bin
out=$(ctrl_cmd scrub)
echo "  scrub after load: $out"
echo "$out" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && cmp -s $MNT/s1.bin /tmp/lrt/s1.orig && cmp -s $MNT/s2.bin /tmp/lrt/s2.orig \
    && cmp -s $MNT/s3.bin /tmp/lrt/s3.orig && cmp -s $MNT/s4.bin /tmp/lrt/s4.orig \
    && pass "load: afterwards parity is clean and the files are intact" \
    || fail "load after" "$out"

# Unmount during a control command: a scrub of a large sparse file (holes
# read and scrub as zeros) is stopped, its client told why, and the daemon
# exits cleanly.
truncate -s 16G $MNT/big.bin
flush_parity $MNT/big.bin
python3 -c "
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect('/tmp/lrt/content/liveraid.content.ctrl')
s.sendall(b'scrub\n')
data = b''
while True:
    chunk = s.recv(4096)
    if not chunk: break
    data += chunk
open(sys.argv[1], 'w').write(data.decode())
" /tmp/lrt/load.scrub &
scrub_cpid=$!
for _ in $(seq 1 50); do
    ctrl_cmd status | grep -q 'busy=scrub' && break
    sleep 0.1
done
st=$(ctrl_cmd status)
lr=$(lr_pids)
fusermount3 -u $MNT
t0=$(date +%s)
wait $scrub_cpid
for _ in $(seq 1 100); do
    [ -n "$(lr_pids)" ] || break
    sleep 0.1
done
t1=$(date +%s)
echo "  status during the scrub: $st"
echo "  scrub client: $(cat /tmp/lrt/load.scrub 2>&1)"
echo "$st" | grep -qP 'busy=scrub .*scrub_pos=\d+/\d+' \
    && grep -qP '^error scrub stopped after \d+ positions: the filesystem is unmounting$' /tmp/lrt/load.scrub \
    && [ -z "$(lr_pids)" ] && [ $((t1 - t0)) -le 5 ] \
    && pass "load: unmount stops a running scrub, tells its client and exits" \
    || fail "load unmount" "status: $st; client: $(cat /tmp/lrt/load.scrub 2>&1); pids before $lr, after $(lr_pids); $((t1 - t0)) s"
grep -q 'unclean' /tmp/lrt/liveraid.log \
    && fail "load unmount" "$(grep unclean /tmp/lrt/liveraid.log)" \
    || true
rm -f /tmp/lrt/s?.orig /tmp/lrt/load.stop /tmp/lrt/load.out /tmp/lrt/load.scrub

# ===================================================================
echo ""
echo "=== Directory times without backing directories; a refusing drive ==="
wipe_data
mount_two

# utimens on a directory whose backing directories are gone: the record
# takes the current time for UTIME_NOW and keeps its time for UTIME_OMIT,
# never the markers' raw values (2^30 - 1 and 2^30 - 2 nanoseconds).
mkdir $MNT/vt
touch -d '2021-03-04 05:06:07' $MNT/vt
rm -rf /tmp/lrt/d1/vt /tmp/lrt/d2/vt
if python3 - "$MNT/vt" << 'PYEOF'
import ctypes, os, sys, time
p = sys.argv[1]
libc = ctypes.CDLL(None, use_errno=True)
class TS(ctypes.Structure):
    _fields_ = [('tv_sec', ctypes.c_long), ('tv_nsec', ctypes.c_long)]
UTIME_NOW, UTIME_OMIT, AT_FDCWD = (1 << 30) - 1, (1 << 30) - 2, -100
def utimensat(a, m):
    ts = (TS * 2)(TS(*a), TS(*m))
    if libc.utimensat(AT_FDCWD, p.encode(), ts, 0) != 0:
        raise OSError(ctypes.get_errno(), 'utimensat')
ok = True
before = os.stat(p).st_mtime_ns
utimensat((1600000000, 0), (0, UTIME_OMIT))         # atime only
if os.stat(p).st_mtime_ns != before:
    print('  UTIME_OMIT changed mtime: %d -> %d' % (before, os.stat(p).st_mtime_ns)); ok = False
t0 = time.time()
utimensat((0, UTIME_NOW), (0, UTIME_NOW))
m = os.stat(p).st_mtime
if abs(m - t0) > 5:
    print('  UTIME_NOW gave mtime %f, now is %f' % (m, t0)); ok = False
sys.exit(0 if ok else 1)
PYEOF
then
    pass "directories: UTIME_NOW and UTIME_OMIT on a directory with no backing directory"
else
    fail "directory utimens" "(see above)"
fi
vt_now=$(stat -c %Y $MNT/vt)

# A drive whose backing directory refuses the new file (EACCES): the file
# goes to the other drive.  Round-robin would put f2 where f1 is not.
mkdir $MNT/ro
echo a > $MNT/ro/f1
f1drv=$(basename $(dirname $(dirname $(ls /tmp/lrt/d?/ro/f1))))
other=$([ "$f1drv" = d1 ] && echo d2 || echo d1)
mkdir -p /tmp/lrt/$other/ro
chmod 555 /tmp/lrt/$other/ro
if echo b > $MNT/ro/f2 2>/dev/null && [ "$(cat $MNT/ro/f2)" = "b" ] \
   && [ -f /tmp/lrt/$f1drv/ro/f2 ] && [ ! -e /tmp/lrt/$other/ro/f2 ]; then
    pass "placement: a drive that refuses the new file is passed over for the next"
else
    fail "refusing drive" "f2 on: $(ls /tmp/lrt/d?/ro/f2 2>&1 | tr '\n' ' ')"
fi
chmod 755 /tmp/lrt/$other/ro
flush_parity $MNT/ro/f2
out=$(ctrl_cmd scrub)
echo "$out" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && pass "placement: parity clean after the retry" \
    || fail "refusing drive parity" "$out"
unmount_fs

grep -qP "^dir\|/vt\|[0-9]+\|[0-9]+\|[0-9]+\|$vt_now\|[0-9]+\|[0-9]+$" /tmp/lrt/content/liveraid.content \
    && ! grep -qP '^dir\|/vt\|.*\|107374182[23]\|[0-9]+$' /tmp/lrt/content/liveraid.content \
    && pass "directories: the record keeps the resolved time" \
    || fail "directory record" "$(grep '^dir|/vt|' /tmp/lrt/content/liveraid.content); stat said $vt_now"

# ===================================================================
echo ""
echo "=== A data drive that hangs on every call, then dies (a FUSE drive) ==="
wipe_data
# d2 is a directory inside a second liveraid mount.  Stopped (SIGSTOP),
# every call into it hangs, through open descriptors too, as a disk that
# stops answering does; killed, every call fails (ENOTCONN); unmounted, an
# empty mountpoint is left.  It runs through a link to the binary, so
# lr_pids does not count it.  A client waiting on a FUSE call the daemon
# has taken cannot be killed, so a watchdog resumes the drive: a call that
# waits on it without a time limit shows up as a slow check, not a hung run.
IN=/tmp/lrt/inner
inner_stop
rm -rf $IN
mkdir -p $IN/d $IN/c $IN/p $IN/mnt
ln -s $BIN $IN/inner-liveraid
cat > $IN/inner.conf << EOF
data i1 $IN/d
parity 1 $IN/p/parity1
content $IN/c/inner.content
mountpoint $IN/mnt
EOF
$IN/inner-liveraid -c $IN/inner.conf -f $IN/mnt >> /tmp/lrt/inner.log 2>&1 &
inner_pid=$!
for _ in $(seq 1 50); do grep -q " $IN/mnt fuse" /proc/mounts && break; sleep 0.1; done
mkdir $IN/mnt/drv
cat > /tmp/lrt/hang.conf << EOF
data d1 /tmp/lrt/d1
data d2 $IN/mnt/drv
data d3 /tmp/lrt/d3
parity 1 /tmp/lrt/parity1/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint $MNT
blocksize 64
placement roundrobin
drive_timeout 2
EOF
$BIN -c /tmp/lrt/hang.conf -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
sleep 1.5
is_mounted || { echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1; }
mkdir $MNT/hd $MNT/hd/empty $MNT/hd/rmd
mkdir -p $IN/mnt/drv/hd/rmd             # on d2 too, whichever drive it went to
for i in 1 2 3 4 5 6; do
    dd if=/dev/urandom of=$MNT/hd/h$i bs=65536 count=2 2>/dev/null
done
flush_parity $MNT/hd/h1
on_d2=$(ls $IN/mnt/drv/hd/ | grep '^h' | head -1)
want_sum=$(md5sum < $MNT/hd/$on_d2)

# Time a command (output to /tmp/lrt/hd.out), adding "name=seconds" to times.
times=""
timed() {
    local name=$1; shift
    local t0; t0=$(date +%s.%N)
    "$@" > /tmp/lrt/hd.out 2>&1 || true
    times="$times $name=$(printf '%.1f' "$(echo "$(date +%s.%N) - $t0" | bc)")"
}
slowest() { echo "$times" | tr ' ' '\n' | grep . | cut -d= -f2 | sort -g | tail -1; }
under() { [ "$(echo "$1 < $2" | bc)" = "1" ]; }

# Stop the drive (with a watchdog), and resume it, waiting until it is
# taken back: the call it hung on finishes and it is used again.
hd_stop() {
    kill -STOP $inner_pid
    ( sleep 30; kill -CONT $inner_pid 2>/dev/null ) &
    watchdog=$!
}
hd_resume() {
    kill -CONT $inner_pid
    kill $watchdog 2>/dev/null || true
    wait $watchdog 2>/dev/null || true
    for _ in $(seq 1 50); do
        ctrl_cmd status | grep -q " absent=- hung=- " && return 0
        sleep 0.2
    done
    return 1
}
hd_xattr() { python3 -c "import os, sys; os.listxattr(sys.argv[1])" "$1"; }
hd_fsyncdir() {
    python3 -c "
import os, sys
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECTORY)
os.fsync(fd)
" "$1"
}

# Each kind of call on its own: the first call into a stopped drive gives
# up after drive_timeout (2 s), whatever it is.  Each reaches its own code:
# the listing is of a directory with no file records (so the drive's
# directory is read, not a file's attributes), and the xattr read follows a
# stat whose answer the kernel keeps for a second (so no lookup comes first).
ok=1
for op in stat read lsfiles lsdir df fsyncdir xattr create; do
    [ $op = xattr ] && stat $MNT/hd/$on_d2 > /dev/null
    hd_stop
    case $op in
    stat)     timed $op stat $MNT/hd/$on_d2 ;;
    read)     timed $op sh -c "md5sum < $MNT/hd/$on_d2 > /tmp/lrt/hd.sum" ;;
    lsfiles)  timed $op ls -l $MNT/hd ;;
    lsdir)    timed $op sh -c "ls -A $MNT/hd/empty > /tmp/lrt/hd.ls" ;;
    df)       timed $op df $MNT ;;
    fsyncdir) timed $op hd_fsyncdir $MNT/hd ;;
    xattr)    timed $op hd_xattr $MNT/hd/$on_d2 ;;
    create)   timed $op sh -c "for i in 1 2 3; do echo n\$i > $MNT/hd/c\$i; done" ;;
    esac
    hd_resume || { ok=0; echo "  drive not taken back after $op"; }
done
echo "  times:$times"
under "$(slowest)" 4 && [ "$ok" = 1 ] \
    && [ "$(cat /tmp/lrt/hd.sum)" = "$want_sum" ] \
    && [ "$(ls $MNT/hd | wc -l)" = "11" ] && [ "$(cat $MNT/hd/c2)" = "n2" ] \
    && [ ! -s /tmp/lrt/hd.ls ] \
    && pass "FUSE drive stopped: stat, read, listing, statfs, fsync of a directory, xattrs and create each wait drive_timeout at most" \
    || fail "stopped drive" "times:$times; sum $(cat /tmp/lrt/hd.sum) want $want_sum; $(ls $MNT/hd | tr '\n' ' ')"

# Once it is hung nothing else waits on it: its files read through parity,
# new files go elsewhere, fsync finishes, and status names it.  (The first
# call is an open, which always reaches the daemon; a stat may be answered
# from the kernel's cache.)
times=""
hd_stop
timed first  sh -c "md5sum < $MNT/hd/$on_d2 > /dev/null"
first=$times
times=""
timed read   sh -c "md5sum < $MNT/hd/$on_d2 > /tmp/lrt/hd.sum"
timed stat   stat $MNT/hd/$on_d2
timed ls     ls -l $MNT/hd
timed df     df $MNT
timed create sh -c "echo new > $MNT/hd/n1"
timed fsync  flush_parity $MNT/hd/n1
timed fsyncd hd_fsyncdir $MNT/hd
timed xattr  hd_xattr $MNT/hd/$on_d2
timed rmdir  rmdir $MNT/hd/rmd
hd_status=$(ctrl_cmd status)
echo "  times:$first |$times"
under "$(slowest)" 1 && [ "$(cat /tmp/lrt/hd.sum)" = "$want_sum" ] \
    && [ "$(cat $MNT/hd/n1)" = "new" ] && [ ! -e $IN/d/drv/hd/n1 ] \
    && echo "$hd_status" | grep -q " absent=d2 hung=d2 " \
    && pass "FUSE drive hung: nothing else waits on it, its files read through parity, new files go elsewhere" \
    || fail "hung drive" "times:$first |$times; sum $(cat /tmp/lrt/hd.sum) want $want_sum; $hd_status"

hd_resume && [ "$(md5sum < $MNT/hd/$on_d2)" = "$want_sum" ] \
    && grep -q "drive 'd2' answers again and is used again" /tmp/lrt/liveraid.log \
    && pass "FUSE drive resumed: taken back once the call it hung on finishes" \
    || fail "resumed drive" "$(ctrl_cmd status)"
# The directory removed while it was hung goes from it too, rather than
# coming back with it.
for _ in $(seq 1 100); do [ -e $IN/mnt/drv/hd/rmd ] || break; sleep 0.2; done
[ ! -e $IN/mnt/drv/hd/rmd ] && [ ! -e $MNT/hd/rmd ] \
    && pass "FUSE drive resumed: a directory removed while it was hung is removed from it" \
    || fail "directory removed while hung" "$(ls -d $IN/mnt/drv/hd/rmd $MNT/hd/rmd 2>&1 | tr '\n' ' ')"

# It dies: every call fails at once (ENOTCONN), then its mountpoint is empty.
kill -9 $inner_pid
wait $inner_pid 2>/dev/null || true
inner_pid=""
times=""
timed stat   stat $MNT/hd/$on_d2
timed read   sh -c "md5sum < $MNT/hd/$on_d2 > /tmp/lrt/hd.sum"
timed ls     ls -l $MNT/hd
timed create sh -c "echo new > $MNT/hd/n2"
dead_sum=$(cat /tmp/lrt/hd.sum)
fusermount3 -u -z $IN/mnt 2>/dev/null || true
timed read2  sh -c "md5sum < $MNT/hd/$on_d2 > /tmp/lrt/hd.sum"
echo "  times:$times"
under "$(slowest)" 1 && [ "$dead_sum" = "$want_sum" ] \
    && [ "$(cat /tmp/lrt/hd.sum)" = "$want_sum" ] && [ "$(cat $MNT/hd/n2)" = "new" ] \
    && ctrl_cmd status | grep -q " absent=d2 hung=- " \
    && pass "FUSE drive killed, then an empty mountpoint: its files read through parity, at once" \
    || fail "dead drive" "times:$times; sums $dead_sum / $(cat /tmp/lrt/hd.sum) want $want_sum; $(ctrl_cmd status)"

t0=$(date +%s.%N)
unmount_fs
t_umount=$(echo "$(date +%s.%N) - $t0" | bc)
[ -z "$(lr_pids)" ] && under "$t_umount" 5 \
    && pass "FUSE drive gone: unmount finishes ($(printf '%.1f' $t_umount) s)" \
    || fail "unmount with a dead drive" "took $t_umount s, pids: $(lr_pids)"
inner_stop
rm -rf $IN

# ===================================================================
echo ""
echo "=== Scale: 100,000 files in one directory ==="
wipe_data
mount_fs
echo seed > $MNT/seed.txt
unmount_fs
# Zero-length files (no positions, no parity), spread over the four drives:
# the real files, and their records added to the content file with a new
# footer (modes are octal).
python3 - /tmp/lrt/content/liveraid.content << 'PYEOF2'
import os, sys, zlib
path = sys.argv[1]
data = open(path, 'rb').read()
body = data[:data.rindex(b'# crc32: ')]
uid, gid = os.getuid(), os.getgid()
recs = [b'dir|/big|40755|%d|%d|1600000000|0\n' % (uid, gid)]
for d in range(1, 5):
    os.makedirs('/tmp/lrt/d%d/big' % d, exist_ok=True)
for k in range(100000):
    recs.append(b'file|d%d|/big/f%06d|0|0|0|1600000000|0|100644|%d|%d\n'
                % (k % 4 + 1, k, uid, gid))
    os.close(os.open('/tmp/lrt/d%d/big/f%06d' % (k % 4 + 1, k),
                     os.O_WRONLY | os.O_CREAT, 0o644))
body += b''.join(recs)
body += b'# crc32: %08X\n' % (zlib.crc32(body) & 0xffffffff)
open(path + '.new', 'wb').write(body)
os.rename(path + '.new', path)
PYEOF2
sc_t() { echo "$(date +%s.%N) - $1" | bc; }
t0=$(date +%s.%N)
$BIN -c $CONF -f $MNT >>/tmp/lrt/liveraid.log 2>&1 &
for _ in $(seq 1 300); do is_mounted && break; sleep 0.1; done
t_mount=$(sc_t $t0)
sc_pid=$(lr_pids)
rss_kb=$(awk '/^VmRSS/ {print $2}' /proc/$sc_pid/status)
t0=$(date +%s.%N); n_ls=$(ls $MNT/big | wc -l); t_ls=$(sc_t $t0)
t0=$(date +%s.%N); n_lsl=$(ls -l $MNT/big | wc -l); t_lsl=$(sc_t $t0)
t0=$(date +%s.%N)
stat $MNT/big/f050000 > /dev/null
echo x > $MNT/big/new.txt
mv $MNT/big/f000001 $MNT/big/renamed
rm $MNT/big/f000002
t_ops=$(sc_t $t0)
t0=$(date +%s.%N); unmount_fs; t_umount=$(sc_t $t0)
saved=$(grep -c '^file|d[1-4]|/big/' /tmp/lrt/content/liveraid.content || true)
echo "  mount ${t_mount}s, ls ${t_ls}s, ls -l ${t_lsl}s, 4 ops ${t_ops}s, unmount ${t_umount}s, RSS ${rss_kb} kB ($((rss_kb * 1024 / 100000)) bytes per file)"
[ "$n_ls" = "100000" ] && [ "$n_lsl" = "100001" ] && [ "$saved" = "100000" ] \
    && grep -q '^file|d[1-4]|/big/renamed|' /tmp/lrt/content/liveraid.content \
    && ! grep -q '^file|d[1-4]|/big/f000002|' /tmp/lrt/content/liveraid.content \
    && pass "scale: 100,000 files listed, changed and saved" \
    || fail "scale" "ls $n_ls, ls -l $n_lsl, saved $saved"
[ "$(echo "$t_mount < 10 && $t_ls < 10 && $t_lsl < 20 && $t_ops < 2 && $t_umount < 10" | bc)" = "1" ] \
    && pass "scale: mount, listing, single operations and unmount within bounds" \
    || fail "scale timing" "mount $t_mount, ls $t_ls, ls -l $t_lsl, ops $t_ops, unmount $t_umount"
[ "$rss_kb" -lt 1000000 ] \
    && pass "scale: memory under 10 kB per file ($((rss_kb * 1024 / 100000)) bytes)" \
    || fail "scale memory" "RSS $rss_kb kB for 100,000 files"

# ===================================================================
echo ""
echo "=== Writes that fail: a parity level parked, a data write refused ==="
wipe_data
# Level 1's parity file and data drive d4 are inside a second liveraid
# mount (as in section 54) whose daemon runs with a file size limit (a soft
# ulimit -f, which prlimit can lift) and SIGXFSZ ignored: a write there at or
# past 256 KiB fails with EFBIG, as one to a full or failing disk fails.
# Level 2 and the other drives are ordinary directories.
IN=/tmp/lrt/inner
inner_stop
rm -rf $IN
mkdir -p $IN/d $IN/c $IN/p $IN/mnt
ln -s $BIN $IN/inner-liveraid
cat > $IN/inner.conf << EOF
data i1 $IN/d
parity 1 $IN/p/parity1
content $IN/c/inner.content
mountpoint $IN/mnt
EOF
> /tmp/lrt/inner.log
( trap '' XFSZ; ulimit -S -f 256; exec $IN/inner-liveraid -c $IN/inner.conf -f $IN/mnt ) \
    >> /tmp/lrt/inner.log 2>&1 &
inner_pid=$!
for _ in $(seq 1 50); do grep -q " $IN/mnt fuse" /proc/mounts && break; sleep 0.1; done
mkdir $IN/mnt/d4 $IN/mnt/p1
cat > /tmp/lrt/fsz.conf << EOF
data d1 /tmp/lrt/d1
data d2 /tmp/lrt/d2
data d3 /tmp/lrt/d3
data d4 $IN/mnt/d4
parity 1 $IN/mnt/p1/liveraid.parity
parity 2 /tmp/lrt/parity2/liveraid.parity
content /tmp/lrt/content/liveraid.content
mountpoint $MNT
blocksize 4
placement roundrobin
EOF
fsz_mount() {
    $BIN -c /tmp/lrt/fsz.conf -f $MNT >> /tmp/lrt/liveraid.log 2>&1 &
    sleep 1.5
    is_mounted || { echo "ERROR: mount failed"; tail -5 /tmp/lrt/liveraid.log; exit 1; }
}
fsz_wait() {        # wait up to 15 s for a log line
    for _ in $(seq 1 150); do
        grep -q "$1" /tmp/lrt/liveraid.log && return 0
        sleep 0.1
    done
    return 1
}
fsz_mount

# 72 files of 256 KiB: over 1100 positions a drive, so level 1's writes
# fail past position 62, more than the 1024 a level may fail.
mkdir $MNT/fs
python3 -c "
import os, sys
for i in range(72):
    with open('%s/fs/f%02d' % (sys.argv[1], i), 'wb') as f:
        f.write(os.urandom(262144))
" $MNT
flush_parity $MNT/fs/f00
fsz_wait "parity level(s) 1: too many writes failed (File too large)" || true
fsz_status=$(ctrl_cmd status)
echo "$fsz_status" | grep -q "^status levels=2 valid=2 parked=1 " \
    && grep -q "parity level(s) 1: too many writes failed (File too large)" /tmp/lrt/liveraid.log \
    && pass "failing writes: a parity level whose writes keep failing (EFBIG) is parked" \
    || fail "parked level" "$fsz_status; $(grep -i 'parity level' /tmp/lrt/liveraid.log | tail -2)"

# Level 2 alone recovers a file whose real file is gone.
lost=$(ls /tmp/lrt/d1/fs | head -1)
want=$(md5sum < $MNT/fs/$lost)
mv /tmp/lrt/d1/fs/$lost /tmp/lrt/lost.gone
got=$(md5sum < $MNT/fs/$lost 2>/dev/null || echo unreadable)
mv /tmp/lrt/lost.gone /tmp/lrt/d1/fs/$lost
[ "$got" = "$want" ] \
    && pass "failing writes: the level still in use recovers a lost file" \
    || fail "recovery with a parked level" "md5 $got, want $want"

# A write across the limit to a file on d4 is cut short: the part before
# the limit lands, the rest fails (EFBIG); the size stays, and the parity
# for what changed is brought up to date.
on_d4=$(ls $IN/mnt/d4/fs | head -1)
short=$(python3 - $MNT/fs/$on_d4 << 'PYEOF2'
import os, sys
p = sys.argv[1]
before = open(p, 'rb').read()
buf = os.urandom(131072)
fd = os.open(p, os.O_WRONLY)
try:
    n = os.pwrite(fd, buf, 196608)
    r = 'short %d' % n
    try:
        os.pwrite(fd, buf[n:], 196608 + n)
        r += ' then written'
    except OSError as e:
        r += ' then ' + e.strerror
except OSError as e:
    r = 'refused ' + e.strerror
os.close(fd)
after = open(p, 'rb').read()
same = (len(after) == 262144 and after[:196608] == before[:196608]
        and after[196608:] == buf[:65536])
print(r, 'as expected' if same else 'other contents')
PYEOF2
)
flush_parity $MNT/fs/$on_d4
fsz_scrub=$(ctrl_cmd scrub)
[ "$short" = "short 65536 then File too large as expected" ] \
    && echo "$fsz_scrub" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && pass "failing writes: a write across the limit is cut short there; parity clean" \
    || fail "short write" "$short; scrub $fsz_scrub"

# A data write past the limit fails; the file and its record stay as they
# were, and parity is clean.
d4_sum=$(md5sum < $MNT/fs/$on_d4)
if dd if=/dev/urandom of=$MNT/fs/$on_d4 bs=65536 count=4 seek=4 conv=notrunc \
      2>/tmp/lrt/fsz.dd; then dd_rc=0; else dd_rc=1; fi
d4_size=$(stat -c %s $MNT/fs/$on_d4)
flush_parity $MNT/fs/$on_d4
fsz_scrub=$(ctrl_cmd scrub)
[ "$dd_rc" = 1 ] && grep -q "File too large" /tmp/lrt/fsz.dd \
    && [ "$d4_size" = 262144 ] && [ "$(md5sum < $MNT/fs/$on_d4)" = "$d4_sum" ] \
    && echo "$fsz_scrub" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && pass "failing writes: a data write past the limit fails and leaves the file as it was; parity clean" \
    || fail "data write failure" "dd rc $dd_rc ($(tail -1 /tmp/lrt/fsz.dd)), size $d4_size, scrub $fsz_scrub"

# The limit lifted: the write works.
prlimit --pid "$inner_pid" --fsize=unlimited
dd if=/dev/urandom of=$MNT/fs/$on_d4 bs=65536 count=4 seek=4 conv=notrunc 2>/dev/null \
    && [ "$(stat -c %s $MNT/fs/$on_d4)" = "524288" ] \
    && pass "failing writes: once the limit is lifted the write works" \
    || fail "write after the limit" "size $(stat -c %s $MNT/fs/$on_d4)"

# The next mount rewrites the parked level; then both levels are clean.
unmount_fs
fsz_mount
back=0
for _ in $(seq 1 150); do
    ctrl_cmd status | grep -q "^status levels=2 valid=1,2 parked=- resync=- " && { back=1; break; }
    sleep 0.2
done
fsz_scrub=$(ctrl_cmd scrub)
[ "$back" = 1 ] && echo "$fsz_scrub" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && pass "failing writes: the next mount rewrites the parked level, parity clean" \
    || fail "parked level rewritten" "$(ctrl_cmd status); scrub $fsz_scrub"
unmount_fs
inner_stop
rm -rf $IN

# ===================================================================
echo ""
echo "=== Inode numbers: kept through renames, a remount and a crash ==="
wipe_data
mount_fs
mkdir -p $MNT/in/a/b
for i in 1 2 3 4 5 6; do echo $i > $MNT/in/f$i; done
echo deep > $MNT/in/a/b/deep
ln -s f1 $MNT/in/l1
# A tree put on a drive and imported, and a directory that only a drive
# holds (no record: its number comes from its path).
mkdir -p /tmp/lrt/d3/imp/sub
echo i > /tmp/lrt/d3/imp/sub/x
ino_import=$(ctrl_cmd "import /imp")
mkdir -p /tmp/lrt/d2/in/bare
# Every path below in/ and imp/ with its st_ino; readdir's d_ino must agree.
ino_dump() {
    python3 - "$MNT" << 'PYEOF'
import os, sys
m = sys.argv[1]
out, bad = [], []
for top in ('in', 'imp'):
    stack = [top]
    out.append((top, os.lstat(m + '/' + top).st_ino))
    while stack:
        rel = stack.pop()
        for e in os.scandir(m + '/' + rel):
            r = rel + '/' + e.name
            ino = os.lstat(m + '/' + r).st_ino
            if e.inode() != ino:
                bad.append(r)
            out.append((r, ino))
            if e.is_dir(follow_symlinks=False):
                stack.append(r)
print('root', os.lstat(m).st_ino)
for r, i in sorted(out):
    print(r, i)
print('readdir-mismatch', ' '.join(bad) or '-')
PYEOF
}
ino_of() { awk -v p="$2" '$1 == p { print $2 }' "$1"; }
IMPLICIT=4611686018427387904        # 2^62: numbers made from a path
ino_dump > /tmp/lrt/ino.1
ino_n=$(grep -cv '^root\|^readdir' /tmp/lrt/ino.1)
ino_dups=$(grep -v '^root\|^readdir' /tmp/lrt/ino.1 | awk '{print $2}' | sort | uniq -d | wc -l)
ino_bare=$(ino_of /tmp/lrt/ino.1 in/bare)
ino_imp=$(ino_of /tmp/lrt/ino.1 imp/sub)
[ "$(ino_of /tmp/lrt/ino.1 root)" = 1 ] && [ "$ino_n" = 15 ] && [ "$ino_dups" = 0 ] \
    && grep -q '^readdir-mismatch -$' /tmp/lrt/ino.1 \
    && [ "$ino_bare" -ge "$IMPLICIT" ] && [ "$ino_imp" -lt "$IMPLICIT" ] \
    && pass "inode numbers: unique, readdir agrees with stat; imported directories have records, a bare one a number from its path" \
    || fail "inode numbers" "$ino_n paths, $ino_dups repeated, bare $ino_bare, imp/sub $ino_imp, import $ino_import; $(grep readdir /tmp/lrt/ino.1)"

# Renames: a file into another directory, a directory with a file and a
# subdirectory below it, an imported directory.  Each keeps its number.
mv $MNT/in/f1 $MNT/in/a/f1moved
mv $MNT/in/a $MNT/in/a2
mv $MNT/imp/sub $MNT/imp/sub2
ino_dump > /tmp/lrt/ino.2
ino_moved=0
for pair in "in/f1 in/a2/f1moved" "in/a in/a2" "in/a/b in/a2/b" "in/a/b/deep in/a2/b/deep" \
            "imp/sub imp/sub2" "imp/sub/x imp/sub2/x" "in/f2 in/f2" "in/bare in/bare" "in/l1 in/l1"; do
    set -- $pair
    [ -n "$(ino_of /tmp/lrt/ino.1 $1)" ] && \
        [ "$(ino_of /tmp/lrt/ino.1 $1)" = "$(ino_of /tmp/lrt/ino.2 $2)" ] && ino_moved=$((ino_moved+1))
done
[ "$ino_moved" = 9 ] && grep -q '^readdir-mismatch -$' /tmp/lrt/ino.2 \
    && pass "inode numbers: renamed files and directories keep theirs" \
    || fail "inode numbers after rename" "$ino_moved of 9 kept; $(grep readdir /tmp/lrt/ino.2)"

# A remount, names looked up in another order: every number as it was
# (libfuse's own would follow the lookup order).
unmount_fs
mount_fs
python3 -c "import os,sys; [os.lstat(sys.argv[1]+'/'+p) for p in ('in/f6','in/f5','imp/sub2/x','in/a2/b/deep')]" $MNT
ino_dump > /tmp/lrt/ino.3
cmp -s /tmp/lrt/ino.2 /tmp/lrt/ino.3 \
    && pass "inode numbers: the same after a remount" \
    || fail "inode numbers after remount" "$(diff /tmp/lrt/ino.2 /tmp/lrt/ino.3 | head -4 | tr '\n' ';')"

# A crash: what was made since the last save keeps its number, and a number
# is not handed out again.  (The mount after an unclean shutdown adopts what
# it finds on the drives: the bare directory gets a record, and with it a
# number of the records' kind, its own from then on.)
rm $MNT/in/f2
echo n > $MNT/in/new1
mkdir $MNT/in/newdir
ln -s new1 $MNT/in/l2
mv $MNT/in/f3 $MNT/in/newdir/f3
flush_parity $MNT/in/new1
ino_dump > /tmp/lrt/ino.4
sleep 0.3
kill -9 $(lr_pids) 2>/dev/null || true
sleep 0.5
fusermount3 -u $MNT 2>/dev/null || true
sleep 0.3
mount_fs
echo n > $MNT/in/new2
ino_dump > /tmp/lrt/ino.5
ino_new2=$(ino_of /tmp/lrt/ino.5 in/new2)
ino_bare5=$(ino_of /tmp/lrt/ino.5 in/bare)
ino_seen=$(cat /tmp/lrt/ino.[1-4] | awk -v n="$ino_new2" '$2 == n' | wc -l)
grep -q 'last shutdown was not clean' /tmp/lrt/liveraid.log \
    && cmp -s <(grep -v '^in/bare ' /tmp/lrt/ino.4) <(grep -v '^in/bare \|^in/new2 ' /tmp/lrt/ino.5) \
    && [ -n "$ino_new2" ] && [ "$ino_seen" = 0 ] && [ "$ino_bare5" -lt "$IMPLICIT" ] \
    && pass "inode numbers: kept through a crash; a new file gets one never used" \
    || fail "inode numbers after a crash" "new2 $ino_new2 (seen $ino_seen times), bare $ino_bare5; $(diff /tmp/lrt/ino.4 /tmp/lrt/ino.5 | head -6 | tr '\n' ';')"
unmount_fs

# ===================================================================
echo ""
echo "=== Replace by rename while others open, read and write the name ==="
wipe_data
mount_fs
mkdir $MNT/race
# One process writes G and renames it over F, again and again (G lands on
# each drive in turn, so F is replaced from its own drive and from others);
# others open F at the same time.  A local filesystem never fails those
# opens.  Here one can fail with ESTALE when two renames race it back to
# back (the kernel retries an ESTALE once): a handful at most.  Nothing else
# may fail, a read sees one whole version, and writes through handles land
# in the file F names, so parity stays clean.
race_run() {    # race_run SECONDS WRITERS READERS
    python3 - "$MNT/race" "$@" << 'PYEOF'
import os, sys, time, errno, multiprocessing as mp
d, secs, nw, nr = sys.argv[1], float(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
F, BS = d + '/F', 65536
def blob(n):
    return (('v%08d|' % n) * (3 * BS // 10 + 1)).encode()[:3 * BS]
with open(F, 'wb') as f:
    f.write(blob(0))
def count(errs, what, e):
    k = what + ':' + errno.errorcode.get(e.errno, str(e.errno))
    errs[k] = errs.get(k, 0) + 1
def renamer(q):
    errs, n, end = {}, 0, time.time() + secs
    while time.time() < end:
        n += 1
        g = d + '/G%d' % (n % 4)
        try:
            with open(g, 'wb') as f:
                f.write(blob(n))
            os.rename(g, F)
        except OSError as e:
            count(errs, 'rename', e)
    q.put((0, errs))
def writer(q, k):
    errs, n, end = {}, 0, time.time() + secs
    while time.time() < end:
        n += 1
        try:
            fd = os.open(F, os.O_RDWR)
        except OSError as e:
            count(errs, 'open', e); continue
        try:
            os.pwrite(fd, (b'w%d-%08d' % (k, n)) * 400, (n % 3) * BS + 100)
        except OSError as e:
            count(errs, 'write', e)
        os.close(fd)
    q.put((n, errs))
def reader(q, k, check):
    errs, n, end = {}, 0, time.time() + secs
    while time.time() < end:
        n += 1
        try:
            fd = os.open(F, os.O_RDONLY)
        except OSError as e:
            count(errs, 'open', e); continue
        try:
            b = os.pread(fd, 3 * BS + 1, 0)
            if check and (len(b) != 3 * BS or b != blob(int(b[1:9]))):
                errs['torn'] = errs.get('torn', 0) + 1
        except (OSError, ValueError) as e:
            errs['read'] = errs.get('read', 0) + 1
        os.close(fd)
    q.put((n, errs))
q = mp.Queue()
ps = [mp.Process(target=renamer, args=(q,))]
ps += [mp.Process(target=writer, args=(q, k)) for k in range(nw)]
ps += [mp.Process(target=reader, args=(q, k, nw == 0)) for k in range(nr)]
for p in ps: p.start()
res = [q.get() for _ in ps]
for p in ps: p.join()
opens = sum(r[0] for r in res)
errs = {}
for r in res:
    for k, v in r[1].items():
        errs[k] = errs.get(k, 0) + v
estale = errs.pop('open:ESTALE', 0)
ok = not errs and estale * 1000 <= opens
print('%s opens=%d estale=%d %s' % ('ok' if ok else 'bad', opens, estale,
      ' '.join('%s=%d' % kv for kv in sorted(errs.items()))))
PYEOF
}
race_a=$(race_run 4 0 2)
echo "$race_a" | grep -q '^ok ' \
    && pass "replace by rename: opens and reads of the name never fail but for a rare ESTALE, and see one whole version ($race_a)" \
    || fail "replace by rename, readers" "$race_a"
race_b=$(race_run 4 2 1)
flush_parity $MNT/race/F
race_scrub=$(ctrl_cmd scrub)
echo "$race_b" | grep -q '^ok ' \
    && echo "$race_scrub" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && pass "replace by rename: writes through handles land in the file the name gives; parity clean ($race_b)" \
    || fail "replace by rename, writers" "$race_b; scrub $race_scrub"
unmount_fs

# ===================================================================
echo ""
echo "=== Directories removed or moved while a drive is missing ==="
wipe_data
mount_fs
mkdir $MNT/gd $MNT/gd/sub $MNT/gr $MNT/gr/in $MNT/gk $MNT/gu $MNT/gc
for i in 1 2 3 4 5 6; do echo $i > $MNT/gd/f$i; done
for f in $(ls /tmp/lrt/d1/gd 2>/dev/null); do
    [ -f /tmp/lrt/d1/gd/$f ] && rm $MNT/gd/$f
done
# Each directory is on d1 too (as a file made there and removed leaves it),
# and gu holds a file there that the array does not know of.
mkdir -p /tmp/lrt/d1/gd/sub /tmp/lrt/d1/gr/in /tmp/lrt/d1/gk /tmp/lrt/d1/gu /tmp/lrt/d1/gc
echo junk > /tmp/lrt/d1/gu/junk
unmount_fs
mv /tmp/lrt/d1 /tmp/lrt/d1.away
mount_fs
g_ops=ok
rm -r $MNT/gd || g_ops="rm -r gd failed"
rmdir $MNT/gu || g_ops="rmdir gu failed"
mv $MNT/gr $MNT/gr2 || g_ops="mv gr failed"
{ rmdir $MNT/gk && mkdir $MNT/gk; } || g_ops="rmdir and mkdir gk failed"
[ "$g_ops" = ok ] && [ ! -e $MNT/gd ] && [ ! -e $MNT/gu ] && [ ! -e $MNT/gr ] \
    && [ -d $MNT/gr2/in ] && [ -d $MNT/gk ] \
    && pass "drive missing: rm -r, rmdir, a directory rename and a new mkdir work" \
    || fail "drive missing" "$g_ops; $(ls $MNT | tr '\n' ' ')"
unmount_fs
g_lines=$(grep -c '^gone|d1|' /tmp/lrt/content/liveraid.content || true)
mv /tmp/lrt/d1.away /tmp/lrt/d1
mount_fs
[ "$g_lines" = 4 ] \
    && [ ! -e /tmp/lrt/d1/gd ] && [ ! -e /tmp/lrt/d1/gr ] && [ -d /tmp/lrt/d1/gk ] \
    && [ -f /tmp/lrt/d1/gu/junk ] \
    && [ ! -e $MNT/gd ] && [ ! -e $MNT/gr ] && [ -d $MNT/gr2/in ] && [ -d $MNT/gk ] \
    && grep -q "removed .* director.* from drives that were missing" /tmp/lrt/liveraid.log \
    && grep -q "/gu was removed while drive 'd1' was missing; on the drive it holds files" /tmp/lrt/liveraid.log \
    && pass "drive back: what it held of removed or moved directories goes, unless wanted again or holding unknown files" \
    || fail "drive back" "$g_lines gone lines; d1: $(cd /tmp/lrt/d1 && ls -d g* 2>/dev/null | tr '\n' ' '); mount: $(ls $MNT | tr '\n' ' ')"
unmount_fs
g_after=$(grep -c '^gone|' /tmp/lrt/content/liveraid.content || true)

# A crash before the next save: the intent log carries the removal.
mv /tmp/lrt/d1 /tmp/lrt/d1.away
mount_fs
rmdir $MNT/gc
sleep 0.3
kill -9 $(lr_pids) 2>/dev/null || true
sleep 0.5
fusermount3 -u $MNT 2>/dev/null || true
sleep 0.3
mv /tmp/lrt/d1.away /tmp/lrt/d1
mount_fs
[ "$g_after" = 0 ] && [ ! -e /tmp/lrt/d1/gc ] && [ ! -e $MNT/gc ] && [ -d $MNT/gr2/in ] \
    && pass "drive back after a crash: the removal is replayed from the intent log" \
    || fail "drive back after a crash" "$g_after gone lines after the sweep; d1/gc: $(ls -d /tmp/lrt/d1/gc 2>&1)"
unmount_fs

# ===================================================================
echo ""
echo "=== Block checksums: damaged blocks found, named and restored ==="
# Round robin over four empty drives: k1..k4 land on four drives, each at
# positions 0-3, so each position holds a block of every file.
wipe_data
mount_fs
for i in 1 2 3 4; do
    dd if=/dev/urandom of=$MNT/k$i bs=65536 count=4 2>/dev/null
done
flush_parity $MNT/k1
real_of() { ls /tmp/lrt/d?/$1; }
drv_of()  { real_of $1 | cut -d/ -f4; }
declare -A ksum
for i in 1 2 3 4; do ksum[$i]=$(md5sum < $MNT/k$i); done
# Bytes a disk returns wrong without an error: written underneath.
spoil() { printf 'not the data' | dd of=$(real_of $1) bs=1 seek=$(($2 * 65536 + 100)) conv=notrunc 2>/dev/null; }
ok_drives=$(for i in 1 2 3 4; do drv_of k$i; done | sort -u | wc -l)
ctrl_cmd status | grep -q " checksums=on$" && [ "$ok_drives" = 4 ] \
    && pass "checksums: on for every drive of a new array" \
    || fail "checksums on" "$(ctrl_cmd status); files on $ok_drives drive(s)"

# A scrub names the damaged block and writes nothing; a repair puts it back.
d_k1=$(drv_of k1)
spoil k1 2
s1=$(ctrl_cmd scrub)
before=$(md5sum < $(real_of k1))
r1=$(ctrl_cmd "scrub repair")
s2=$(ctrl_cmd scrub)
echo "$s1" | grep -qP '^done [1-9]\d* 1 errors=0$' && [ "$before" != "${ksum[1]}" ] \
    && grep -q "scrub: drive '$d_k1': the block of /k1 at offset 131072 does not match its checksum; parity restores it" /tmp/lrt/liveraid.log \
    && pass "scrub: a damaged block is named, with the file, offset and drive, and left alone" \
    || fail "scrub of a damaged block" "$s1; $(grep 'checksum' /tmp/lrt/liveraid.log | tail -n 2)"
echo "$r1" | grep -qP '^done [1-9]\d* 1 fixed=1 errors=0$' \
    && echo "$s2" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && [ "$(md5sum < $(real_of k1))" = "${ksum[1]}" ] && [ "$(md5sum < $MNT/k1)" = "${ksum[1]}" ] \
    && grep -q "repair: drive '$d_k1': the block of /k1 at offset 131072 does not match its checksum; restored from parity" /tmp/lrt/liveraid.log \
    && pass "repair: the damaged block is restored from parity, on the drive and through the mount" \
    || fail "repair of a damaged block" "$r1; then $s2"

# The drain finds one too: a block of k2 goes bad, then k3 (another drive)
# is written at the same position.  Parity there still describes k2's
# block as it was, and with two levels gives it back along with k3's old
# block.
spoil k2 1
dd if=/dev/urandom of=$MNT/k3 bs=65536 seek=1 count=1 conv=notrunc 2>/dev/null
ksum[3]=$(md5sum < $MNT/k3)
flush_parity $MNT/k3
wait_log "drive '$(drv_of k2)': the block of /k2 at offset 65536 did not match its checksum; restored from parity" || true
s3=$(ctrl_cmd scrub)
grep -q "the block of /k2 at offset 65536 did not match its checksum; restored from parity" /tmp/lrt/liveraid.log \
    && [ "$(md5sum < $(real_of k2))" = "${ksum[2]}" ] && [ "$(md5sum < $MNT/k3)" = "${ksum[3]}" ] \
    && echo "$s3" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && pass "drain: a damaged block met while another drive's block there changed is restored" \
    || fail "drain-time damage" "$s3; k2 $(md5sum < $(real_of k2)) want ${ksum[2]}"

# A file read through parity, with its drive missing, from a block that has
# gone bad: the read fails rather than hand out what came out.
spoil k1 3
d_k4=$(drv_of k4)
unmount_fs
mv /tmp/lrt/$d_k4 /tmp/lrt/$d_k4.away     # missing: its directory is gone
mount_fs
md5sum < $MNT/k4 > /tmp/lrt/k4.sum 2>/tmp/lrt/k4.err && k4rc=0 || k4rc=$?
dd if=$MNT/k4 bs=65536 count=3 2>/dev/null | cmp -s - <(dd if=/tmp/lrt/$d_k4.away/k4 bs=65536 count=3 2>/dev/null) \
    && k4head=ok || k4head=bad
unmount_fs
mv /tmp/lrt/$d_k4.away /tmp/lrt/$d_k4
[ "$k4rc" != 0 ] && grep -qi "input/output error" /tmp/lrt/k4.err && [ "$k4head" = ok ] \
    && grep -q "/k4: the block at offset 196608, rebuilt from parity, does not match its checksum" /tmp/lrt/liveraid.log \
    && pass "degraded read: a block rebuilt from a damaged one fails (EIO); the others read" \
    || fail "degraded read through damage" "rc $k4rc, head $k4head, $(cat /tmp/lrt/k4.err)"
mount_fs
r2=$(ctrl_cmd "scrub repair")
echo "$r2" | grep -qP '^done [1-9]\d* 1 fixed=1 errors=0$' && [ "$(md5sum < $(real_of k1))" = "${ksum[1]}" ] \
    && pass "repair: and with the drive back the damaged block is put back" \
    || fail "repair after the drive is back" "$r2"

# The machine went down (the intent log is another boot's): a block that
# does not match its checksum may have been written then, so it is taken as
# it is, until a repair has checked everything.
echo more >> $MNT/k4
sleep 0.3
crash_fs
sed -i 's/^# boot: .*/# boot: 00000000-0000-0000-0000-000000000000/' $CONTENT.log
mount_fs
st1=$(ctrl_cmd status)
spoil k2 2
r3=$(ctrl_cmd "scrub repair")
st2=$(ctrl_cmd status)
grep -q "the intent log is from before the machine restarted" /tmp/lrt/liveraid.log \
    && echo "$st1" | grep -q " checksums=suspect$" && grep -q "^# checksums: suspect$" $CONTENT \
    && echo "$r3" | grep -qP '^done [1-9]\d* 1 fixed=1 errors=0$' \
    && grep -q "/k2 at offset 131072 does not match its checksum; it may have been written just before the machine went down, so it is taken as it is" /tmp/lrt/liveraid.log \
    && [ "$(md5sum < $(real_of k2))" != "${ksum[2]}" ] \
    && echo "$st2" | grep -q " checksums=on$" \
    && echo "$(ctrl_cmd scrub)" | grep -qP '^done [1-9]\d* 0 errors=0$' \
    && pass "after the machine went down: blocks are taken as written until a repair has checked them all" \
    || fail "suspect checksums" "$st1 / $r3 / $st2"
unmount_fs
! grep -q "^# checksums: suspect$" $CONTENT \
    && pass "checksums trusted again at the next mount" \
    || fail "suspect flag kept" "$(grep checksums $CONTENT)"

# ===================================================================
echo ""
echo "========================================"
echo "  $PASS passed,  $FAIL failed,  $SKIP skipped"
echo "========================================"
SUMMARY_DONE=1
trap - ERR                   # the exit status below is not an abort
[ "$FAIL" = "0" ]
