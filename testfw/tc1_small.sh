#!/bin/bash
# TC1: C1 small file recovery (LOCAL + early EXTENTS format, < 4KB)
# Tests: 100B, 1KB, 3KB files — verify LOCAL/EXTENTS format data recovery
#
# Strategy: Create files, unmount, mark inodes as deleted (di_nlink=0)
# while preserving extent info. This simulates crash-before-xfs_inactive.
set -u

WORK=${WORK:-/mnt/work}
TARGET_MNT=${TARGET_MNT:-/mnt/target}
LOG_DIR=${LOG_DIR:-$WORK/logs}
RECOVER_BASE=${RECOVER_BASE:-$WORK/recover_out}
TOOL=${TOOL:-$WORK/xfs_recover/db/xfsrecover}
DEV=/dev/vdb1

die() { echo "[FATAL] $*" >&2; exit 1; }
log() { echo "[$(date +%H:%M:%S)] $*"; }

TS=$(date +%Y%m%d_%H%M%S)
TEST_LOG="$LOG_DIR/tc1_small_${TS}.log"
OUTDIR="$RECOVER_BASE/tc1_small_${TS}"

exec > >(tee "$TEST_LOG") 2>&1
log "========== TC1: C1 small file recovery (100B, 1KB, 3KB) =========="

# ─── Cleanup ───
sudo umount "$DEV" 2>/dev/null || sudo umount -l "$DEV" 2>/dev/null || true
sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 1

# ─── Phase 1: Create small files ───
log "=== Phase 1: Creating small test files ==="
sudo mkfs.xfs -f -m crc=1 "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$TARGET_MNT"
sudo chown ubuntu:ubuntu "$TARGET_MNT"

mkdir -p "$TARGET_MNT/small_test"

# T1.1: 100B text file
echo "This is a very small text file for recovery testing purposes. It contains short content." > "$TARGET_MNT/small_test/f_100b.txt"

# T1.2: 1KB binary file
dd if=/dev/urandom of="$TARGET_MNT/small_test/f_1k.bin" bs=1K count=1 2>/dev/null

# T1.3: 3KB text file
dd if=/dev/urandom of="$TARGET_MNT/small_test/f_3k.bin" bs=3K count=1 2>/dev/null

sync
sudo xfs_freeze -f "$TARGET_MNT" 2>/dev/null
sudo xfs_freeze -u "$TARGET_MNT" 2>/dev/null
sync

# Record file info and hashes
log "Files created:"
INO_LIST="/tmp/tc1_inodes_${TS}.txt"
> "$INO_LIST"
for f in "$TARGET_MNT"/small_test/f_*; do
    fname=$(basename "$f")
    ino=$(stat -c %i "$f")
    sz=$(stat -c %s "$f")
    fmt="?"
    # Try to detect format via xfs_bmap
    exts=$(sudo xfs_bmap -vp "$f" 2>/dev/null | grep -c '^\s')
    [ -z "$exts" ] && exts=0
    if [ "$exts" -eq 0 ]; then
        fmt="LOCAL"
    else
        fmt="EXTENTS($exts)"
    fi
    log "  $fname  ino=$ino  size=$sz  fmt=$fmt"
    echo "$ino $fname $sz $exts" >> "$INO_LIST"
done

ORIG_HASHES="/tmp/tc1_orig_hashes_${TS}.txt"
(cd "$TARGET_MNT" && sha256sum small_test/f_*) > "$ORIG_HASHES"
log ""
log "Original hashes:"
cat "$ORIG_HASHES"

# Get inode data fork info for each file (we need to know format)
log ""
log "Inode formats (before unmount):"
while IFS=' ' read -r ino fname sz extcount; do
    fmt=$(sudo xfs_db -r -c "inode $ino" -c "p core.format" "$DEV" 2>/dev/null | grep -o '[0-9]\+')
    nents=$(sudo xfs_db -r -c "inode $ino" -c "p core.nextents" "$DEV" 2>/dev/null | grep 'nextents' | grep -o '[0-9]\+')
    log "  ino=$ino ($fname): format=$fmt nextents=$nents"
done < "$INO_LIST"

# ─── Phase 2: Clean unmount, then mark inodes as deleted ───
log ""
log "=== Phase 2: Unmount + mark inodes deleted via xfs_db ==="
sudo umount "$TARGET_MNT"

# For each target file, set di_nlink=0 to simulate deletion
# while preserving extent info
while IFS=' ' read -r ino fname sz extcount; do
    log "Marking inode $ino ($fname) as deleted (nlink=0)..."
    sudo xfs_db -x -c "inode $ino" -c "write core.nlinkv2 0" "$DEV" 2>/dev/null
done < "$INO_LIST"

# Also set the root dir inode's atime to non-zero so it's not classified as DEL_LOW
# (inode 128 was being classified as low-tier)

# Verify the changes
log ""
log "Inode state after marking:"
while IFS=' ' read -r ino fname sz extcount; do
    mode=$(sudo xfs_db -r -c "inode $ino" -c "p core.mode" "$DEV" 2>/dev/null | grep -o '[0-9]\+')
    nlink=$(sudo xfs_db -r -c "inode $ino" -c "p core.nlinkv2" "$DEV" 2>/dev/null | grep -o '[0-9]\+')
    nents=$(sudo xfs_db -r -c "inode $ino" -c "p core.nextents" "$DEV" 2>/dev/null | grep -o '[0-9]\+')
    log "  ino=$ino: mode=$mode nlink=$nlink nextents=$nents"
done < "$INO_LIST"

# ─── Phase 3: Run recovery ───
log ""
log "=== Phase 3: Running recovery ==="
mkdir -p "$OUTDIR"
(cd "$OUTDIR" && timeout 180 sudo "$TOOL" "$DEV" 2>&1)

log ""
log "=== C1 inode output ==="
grep "C1:" "$TEST_LOG" | head -30

# ─── Phase 4: Verify recovered files ───
log ""
log "=== Phase 4: Verifying recovered files ==="
RDIR="$OUTDIR/RECOVER"

if [ ! -d "$RDIR/files" ]; then
    log "No RECOVER/files directory"
    die "TC1 FAIL: No recovered files directory"
fi

VERIFIED=0
FOUND=0

log "Recovered files:"
ls -lhS "$RDIR/files/" 2>/dev/null

for rf in "$RDIR"/files/*.recovered; do
    [ -f "$rf" ] || continue
    FOUND=$((FOUND + 1))
    rname=$(basename "$rf")
    rsize=$(stat -c %s "$rf" 2>/dev/null)
    rsha=$(sha256sum "$rf" 2>/dev/null | awk '{print $1}')

    log ""
    log "Checking: $rname (size=$rsize)"

    # Try matching by sha256
    OLINE=$(grep "$rsha" "$ORIG_HASHES" 2>/dev/null)
    if [ -n "$OLINE" ]; then
        ONAME=$(echo "$OLINE" | awk '{print $2}' | sed 's|small_test/||')
        log "  ✓ SHA256 MATCH: $ONAME"
        VERIFIED=$((VERIFIED + 1))
    else
        log "  ✗ No sha256 match"
        log "    recovered sha256: $rsha"
        log "    expected:"
        cat "$ORIG_HASHES" | while read line; do log "      $line"; done
    fi
done

log ""
grep -A15 "Recovery complete" "$TEST_LOG" | tail -16

if [ "$VERIFIED" -ge 1 ]; then
    log "TC1 PASS: $VERIFIED / $FOUND files verified"
else
    log "TC1 FAIL: 0 / $FOUND files verified"
fi

log "TC1 DONE"
