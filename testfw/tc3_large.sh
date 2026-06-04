#!/bin/bash
# TC3: C1 large file recovery (500MB, 1GB, 2GB)
# Tests large file extent recovery with forced metadata flush before unmount.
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
TEST_LOG="$LOG_DIR/tc3_large_${TS}.log"
OUTDIR="$RECOVER_BASE/tc3_large_${TS}"

exec > >(tee "$TEST_LOG") 2>&1
log "========== TC3: C1 large file recovery (500MB, 1GB, 2GB) =========="

# ─── Cleanup ───
sudo umount "$DEV" 2>/dev/null || sudo umount -l "$DEV" 2>/dev/null || true
sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 1

# ─── Phase 1: Create large files ───
log "=== Phase 1: Creating large test files ==="
sudo mkfs.xfs -f -m crc=1 "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$TARGET_MNT"
sudo chown ubuntu:ubuntu "$TARGET_MNT"

log "Creating 500MB file..."
dd if=/dev/urandom of="$TARGET_MNT/f_500m.bin" bs=1M count=500 oflag=sync 2>/dev/null

log "Creating 1GB file..."
dd if=/dev/urandom of="$TARGET_MNT/f_1g.bin" bs=1M count=1024 oflag=sync 2>/dev/null

log "Creating 2GB file..."
dd if=/dev/urandom of="$TARGET_MNT/f_2g.bin" bs=1M count=2048 oflag=sync 2>/dev/null

# Force all metadata to disk (freeze+unfreeze flushes journal too)
sync
sudo xfs_freeze -f "$TARGET_MNT" 2>/dev/null
sudo xfs_freeze -u "$TARGET_MNT" 2>/dev/null
sync

INO_LIST="/tmp/tc3_inodes_${TS}.txt"
> "$INO_LIST"

for f in "$TARGET_MNT"/f_*.bin; do
    fname=$(basename "$f")
    ino=$(stat -c %i "$f")
    sz=$(stat -c %s "$f" 2>/dev/null)
    exts=$(sudo xfs_bmap -vp "$f" 2>/dev/null | grep -c '^\s')
    [ -z "$exts" ] && exts=0
    hash=$(sha256sum "$f" | awk '{print $1}')
    fmt_raw=$(sudo xfs_db -r -c "inode $ino" -c "p core.format" "$DEV" 2>/dev/null | grep -o '[0-9]\+')
    case "$fmt_raw" in
        1) FMT_STR="LOCAL" ;;
        2) FMT_STR="EXTENTS" ;;
        3) FMT_STR="BMBT" ;;
        *) FMT_STR="raw=$fmt_raw" ;;
    esac
    log "  $fname  ino=$ino  size=$sz  extents=$exts  fmt=$FMT_STR"
    echo "$ino $fname $sz $exts $hash" >> "$INO_LIST"
done

# ─── Phase 2: Clean unmount + mark all deleted ───
log ""
log "=== Phase 2: Unmount + mark inodes deleted ==="
sudo umount "$TARGET_MNT"

while IFS=' ' read -r ino fname sz exts hash; do
    log "Marking ino=$ino ($fname) as deleted..."
    sudo xfs_db -x -c "inode $ino" -c "write core.nlinkv2 0" "$DEV" 2>/dev/null
done < "$INO_LIST"

log "Verifying inode state:"
while IFS=' ' read -r ino fname sz exts hash; do
    nlink=$(sudo xfs_db -r -c "inode $ino" -c "p core.nlinkv2" "$DEV" 2>/dev/null | tail -1 | grep -o '[0-9]\+')
    nents=$(sudo xfs_db -r -c "inode $ino" -c "p core.nextents" "$DEV" 2>/dev/null | tail -1 | grep -o '[0-9]\+')
    log "  ino=$ino: nlink=$nlink nextents=$nents"
done < "$INO_LIST"

# ─── Phase 3: Run recovery ───
log ""
log "=== Phase 3: Running recovery ==="
mkdir -p "$OUTDIR"
(cd "$OUTDIR" && timeout 300 sudo "$TOOL" "$DEV" 2>&1)

# ─── Phase 4: Verify all files ───
log ""
log "=== Phase 4: Verifying ==="
RDIR="$OUTDIR/RECOVER"

if [ ! -d "$RDIR/files" ]; then
    die "TC3 FAIL: No recovered files"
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

    # Match by sha256
    OLINE=$(grep " $rsha$" "$INO_LIST" 2>/dev/null)
    if [ -n "$OLINE" ]; then
        ONAME=$(echo "$OLINE" | awk '{print $2}')
        OSZ=$(echo "$OLINE" | awk '{print $3}')
        log "  ✓ MATCH: $ONAME (expected=$OSZ, got=$rsize)"
        VERIFIED=$((VERIFIED + 1))
    else
        log "  ✗ No match for sha256=$rsha"
    fi
done

log ""
grep -A15 "Recovery complete" "$TEST_LOG" | tail -16

if [ "$VERIFIED" -ge 1 ]; then
    log "TC3 PASS: $VERIFIED / $FOUND files verified"
else
    log "TC3 FAIL: 0 / $FOUND files verified"
fi

log "TC3 DONE"
