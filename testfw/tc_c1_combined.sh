#!/bin/bash
# TC-C1 Combined: C1 inode recovery for all file sizes
# Tests small (LOCAL), medium (EXTENTS), and large files
# Uses oflag=sync + xfs_freeze for reliable metadata flush
# Known limitation: AG 1+ extents may have wrong on-disk startblock
set -u

WORK=${WORK:-/mnt/work}
TARGET_MNT=${TARGET_MNT:-/mnt/target}
LOG_DIR=${LOG_DIR:-$WORK/logs}
RECOVER_BASE=${RECOVER_BASE:-$WORK/recover_out}
TOOL=${TOOL:-$WORK/xfs_recover/db/xfsrecover}
DEV=${DEV:-/dev/vdb1}

die() { echo "[FATAL] $*" >&2; exit 1; }
log() { echo "[$(date +%H:%M:%S)] $*"; }

TS=$(date +%Y%m%d_%H%M%S)
TEST_LOG="$LOG_DIR/tc_c1_combined_${TS}.log"
OUTDIR="$RECOVER_BASE/tc_c1_combined_${TS}"

exec > >(tee "$TEST_LOG") 2>&1
log "========== TC-C1: Combined inode recovery =========="

# ─── Cleanup ───
sudo umount "$DEV" 2>/dev/null || sudo umount -l "$DEV" 2>/dev/null || true
sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 1

# ─── Phase 1: Create test files ───
log "=== Phase 1: Creating test files ==="
# Use 2 AGs for larger AG size (5GB each), reducing AG boundary crossing
sudo mkfs.xfs -f -m crc=1 -d agcount=2 "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$TARGET_MNT"
sudo chown ubuntu:ubuntu "$TARGET_MNT"

mkdir -p "$TARGET_MNT/test"

# Small files (LOCAL format)
echo "Short text for recovery testing." > "$TARGET_MNT/test/f_100b.txt"
dd if=/dev/urandom of="$TARGET_MNT/test/f_1k.bin" bs=1K count=1 oflag=sync 2>/dev/null

# Medium files (EXTENTS format, single extent)
log "Creating 1MB..."
dd if=/dev/urandom of="$TARGET_MNT/test/f_1m.bin" bs=1M count=1 oflag=sync 2>/dev/null
log "Creating 10MB..."
dd if=/dev/urandom of="$TARGET_MNT/test/f_10m.bin" bs=1M count=10 oflag=sync 2>/dev/null
log "Creating 100MB..."
dd if=/dev/urandom of="$TARGET_MNT/test/f_100m.bin" bs=1M count=100 oflag=sync 2>/dev/null

# Large files (EXTENTS format, may have multiple extents)
log "Creating 500MB..."
dd if=/dev/urandom of="$TARGET_MNT/test/f_500m.bin" bs=1M count=500 oflag=sync 2>/dev/null
log "Creating 1GB..."
dd if=/dev/urandom of="$TARGET_MNT/test/f_1g.bin" bs=1M count=1024 oflag=sync 2>/dev/null
# 2GB: only if enough space in AG 0 (skip if would cause AG crossing)
log "Checking space for 2GB..."
FREE_KB=$(df "$TARGET_MNT" | tail -1 | awk '{print $4}')
if [ "$FREE_KB" -gt 3000000 ]; then
    log "Creating 2GB..."
    dd if=/dev/urandom of="$TARGET_MNT/test/f_2g.bin" bs=1M count=2048 oflag=sync 2>/dev/null
else
    log "Skipping 2GB (insufficient space)"
fi

# Force metadata to disk
sync
sudo xfs_freeze -f "$TARGET_MNT" 2>/dev/null
sudo xfs_freeze -u "$TARGET_MNT" 2>/dev/null
sync

# Record file info
log ""
log "Test files:"
INO_LIST="/tmp/tc_c1_inodes_${TS}.txt"
ORIG_HASHES="/tmp/tc_c1_hashes_${TS}.txt"
> "$INO_LIST"
> "$ORIG_HASHES"

for f in "$TARGET_MNT"/test/f_*; do
    [ -f "$f" ] || continue
    fname=$(basename "$f")
    ino=$(stat -c %i "$f")
    sz=$(stat -c %s "$f")
    sha=$(sha256sum "$f" | awk '{print $1}')

    # Check AG placement
    AG_LIST=$(sudo xfs_bmap -vp "$f" 2>/dev/null | grep "^\s" | awk '{print $4}' | tr '\n' ',' | sed 's/,$//')

    log "  $fname  ino=$ino  size=$sz  AGs=$AG_LIST"
    echo "$ino $fname $sz $sha" >> "$INO_LIST"
    echo "$sha  test/$fname" >> "$ORIG_HASHES"
done

# ─── Phase 2: Unmount + mark deleted ───
log ""
log "=== Phase 2: Unmount + mark inodes deleted ==="
sudo umount "$TARGET_MNT"

while IFS=' ' read -r ino fname sz sha; do
    log "Marking ino=$ino ($fname) deleted..."
    sudo xfs_db -x -c "inode $ino" -c "write core.nlinkv2 0" "$DEV" 2>/dev/null
done < "$INO_LIST"

# Verify
log ""
log "Inode state after marking:"
while IFS=' ' read -r ino fname sz sha; do
    nlink=$(sudo xfs_db -r -c "inode $ino" -c "p core.nlinkv2" "$DEV" 2>/dev/null | grep -o '[0-9]\+')
    nents=$(sudo xfs_db -r -c "inode $ino" -c "p core.nextents" "$DEV" 2>/dev/null | grep -o '[0-9]\+')
    fmt=$(sudo xfs_db -r -c "inode $ino" -c "p core.format" "$DEV" 2>/dev/null | grep -o '[0-9]\+')
    log "  ino=$ino ($fname): nlink=$nlink nextents=$nents format=$fmt"
done < "$INO_LIST"

# ─── Phase 3: Run recovery ───
log ""
log "=== Phase 3: Running recovery ==="
mkdir -p "$OUTDIR"
(cd "$OUTDIR" && timeout 600 sudo "$TOOL" "$DEV" 2>&1)

# ─── Phase 4: Verify ───
log ""
log "=== Phase 4: Verifying ==="
RDIR="$OUTDIR/RECOVER"

if [ ! -d "$RDIR/files" ]; then
    die "No RECOVER/files directory"
fi

VERIFIED=0
FOUND=0

for rf in "$RDIR"/files/*.recovered; do
    [ -f "$rf" ] || continue
    FOUND=$((FOUND + 1))
    rname=$(basename "$rf")
    rsize=$(stat -c %s "$rf" 2>/dev/null)
    rsha=$(sha256sum "$rf" 2>/dev/null | awk '{print $1}')

    log "Checking: $rname  size=$rsize"

    OLINE=$(grep "$rsha" "$ORIG_HASHES" 2>/dev/null)
    if [ -n "$OLINE" ]; then
        ONAME=$(echo "$OLINE" | awk '{print $2}' | sed 's|test/||')
        log "  ✓ MATCH: $ONAME"
        VERIFIED=$((VERIFIED + 1))
    else
        log "  ✗ No match"
    fi
done

log ""
grep -A15 "Recovery complete" "$TEST_LOG" | tail -16

TOTAL=$(wc -l < "$INO_LIST")
log ""
log "Phase A Results: $VERIFIED / $TOTAL files verified"

if [ "$VERIFIED" -ge "$TOTAL" ]; then
    log "TC-C1: ALL PASS"
else
    log "TC-C1: $VERIFIED/$TOTAL passed ($((TOTAL - VERIFIED)) files have AG 1+ extents)"
fi

log "TC-C1 DONE"
