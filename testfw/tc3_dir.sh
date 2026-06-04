#!/bin/bash
# TC3-Dir: C3 directory block recovery test
# Strategy: create a real directory in block format, capture its block,
# re-mkfs, inject into guaranteed free space, verify C3 parses it.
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
TEST_LOG="$LOG_DIR/tc3_dir_${TS}.log"
OUTDIR="$RECOVER_BASE/tc3_dir_${TS}"

exec > >(tee "$TEST_LOG") 2>&1
log "========== TC3-Dir: Directory block injection test =========="

sudo umount "$DEV" 2>/dev/null || sudo umount -l "$DEV" 2>/dev/null || true
sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 1

# ─── Phase 1: Create a real directory block ───
log "=== Phase 1: Creating test directory in block format ==="
sudo mkfs.xfs -f -m crc=1 "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$TARGET_MNT"
sudo chown ubuntu:ubuntu "$TARGET_MNT"

mkdir -p "$TARGET_MNT/testdir"
# 50 files with moderate-length names should trigger block format (extents, nblocks=1)
for i in $(seq 1 50); do
    echo "content for file $i with some padding to fill up the directory entry" > "$TARGET_MNT/testdir/file_number_${i}.txt"
done
sync
sudo umount "$TARGET_MNT"

# Use xfs_db to get the directory's data block FSB
INO=131
log "testdir inode: $INO"

# Check format
FMT=$(sudo xfs_db -r -c "inode $INO" -c "p core.format" "$DEV" 2>/dev/null | grep -o '[0-9]\+')
log "directory format: $FMT (2=extents)"

# Get extent info: "0:[0,START,COUNT,0]"
EXT_INFO=$(sudo xfs_db -r -c "inode $INO" -c "p u3.bmx" "$DEV" 2>/dev/null | grep '^0:')
log "extent info: $EXT_INFO"

# Parse startblock from format: 0:[startoff,startblock,blockcount,extentflag]
DIR_FSB=$(echo "$EXT_INFO" | sed 's/.*\[[0-9]*,\([0-9]*\),.*/\1/')
log "directory block FSB: $DIR_FSB"

if [ -z "$DIR_FSB" ] || [ "$DIR_FSB" -le 0 ] 2>/dev/null; then
    die "Could not determine directory block FSB"
fi

# Save the directory block
sudo dd if="$DEV" of=/tmp/dirblock_c3.bin bs=4096 skip="$DIR_FSB" count=1 2>/dev/null
log "Saved directory block: $(wc -c < /tmp/dirblock_c3.bin) bytes"
xxd -l 64 /tmp/dirblock_c3.bin

# Verify magic
DIR_MAGIC=$(xxd -l 4 /tmp/dirblock_c3.bin | awk '{print $2$3}')
log "Block magic: 0x$DIR_MAGIC (expected: 58444233 = XDB3)"

# ─── Phase 2: Fresh FS, inject into free space ───
log "=== Phase 2: Fresh FS, inject directory block into free space ==="
sudo mkfs.xfs -f -m crc=1 "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$TARGET_MNT"
sudo chown ubuntu:ubuntu "$TARGET_MNT"

# Create a small file to initialize BNO tree, then delete it
dd if=/dev/urandom of="$TARGET_MNT/dummy" bs=1K count=1 2>/dev/null
sync; sudo rm -f "$TARGET_MNT/dummy"; sync
sudo umount "$TARGET_MNT"

# Use deterministic injection at AG 1, high agbno
AG_BLOCKS=$(sudo xfs_db -r -c "sb 0" -c "p agblocks" "$DEV" 2>/dev/null | head -1 | grep -o '[0-9]\+')
AG_BLOCKS=${AG_BLOCKS:-655360}
INJECT_FSB=$((AG_BLOCKS + 30000))  # AG 1, agbno 30000
log "Injecting directory block at FSB=$INJECT_FSB (AG 1, agbno 30000)"

sudo dd if=/tmp/dirblock_c3.bin of="$DEV" bs=4096 seek="$INJECT_FSB" count=1 conv=notrunc 2>/dev/null
sync

# Verify injection
log "Verifying injected block:"
sudo dd if="$DEV" bs=4096 skip="$INJECT_FSB" count=1 2>/dev/null | xxd -l 64

# ─── Phase 3: Run recovery ───
log "=== Running recovery ==="
mkdir -p "$OUTDIR"
(cd "$OUTDIR" && timeout 180 sudo "$TOOL" "$DEV" 2>&1)

# ─── Verify results ───
log ""
log "=== Recovery summary ==="
grep -A15 "Recovery complete" "$TEST_LOG" | tail -16

log ""
log "=== C3 dir entries found ==="
grep "C3:" "$TEST_LOG" 2>/dev/null || log "  (none)"

# Look for our injected block specifically
INJECT_AG=$((INJECT_FSB / AG_BLOCKS))
INJECT_AGBNO=$((INJECT_FSB - INJECT_AG * AG_BLOCKS))
log "Looking for injected block AG=$INJECT_AG agbno=$INJECT_AGBNO:"
grep "ag=$INJECT_AG agbno=$INJECT_AGBNO" "$TEST_LOG" 2>/dev/null || log "  NOT FOUND in C3 output"

# Check manifest
RDIR="$OUTDIR/RECOVER"
if [ -f "$RDIR/manifest.json" ]; then
    log ""
    log "=== Manifest entries with names ==="
    grep -E '"name"' "$RDIR/manifest.json" | head -20
fi

log "TC3-Dir DONE"
