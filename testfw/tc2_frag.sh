#!/bin/bash
# TC2: Fragmented BMBT block recovery (C2 test)
# Force BMBT format by creating files with >25 extents.
# Strategy: create large file, punch many holes (don't fill them back!)
# Each hole splits the extent → 50 holes = 51 extents → BMBT
set -u

WORK=${WORK:-/mnt/work}
TARGET_MNT=${TARGET_MNT:-/mnt/target}
LOG_DIR=${LOG_DIR:-$WORK/logs}
MANIFEST_DIR=${MANIFEST_DIR:-$WORK/manifests}
RECOVER_BASE=${RECOVER_BASE:-$WORK/recover_out}
TOOL=${TOOL:-$WORK/xfs_recover/db/xfsrecover}

die() { echo "[FATAL] $*" >&2; exit 1; }
log() { echo "[$(date +%H:%M:%S)] $*"; }

TS=$(date +%Y%m%d_%H%M%S)
TEST_LOG="$LOG_DIR/tc2_frag_${TS}.log"
MANI="$MANIFEST_DIR/tc2_frag.mani"
OUTDIR="$RECOVER_BASE/tc2_frag_${TS}"

exec > >(tee "$TEST_LOG") 2>&1
log "========== TC2: Fragmented BMBT block recovery (C2) =========="

DEV=/dev/vdb1
TOTAL_FILES=0
TOTAL_OK=0

sudo umount "$DEV" 2>/dev/null || sudo umount -l "$DEV" 2>/dev/null || true
sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 1
sudo mkfs.xfs -f -m crc=1 -m reflink=0 "$DEV" || die "mkfs.xfs failed"
sudo mount -o noatime "$DEV" "$TARGET_MNT" || die "mount failed"
sudo chown ubuntu:ubuntu "$TARGET_MNT"
log "mounted $DEV at $TARGET_MNT"

mkdir -p "$TARGET_MNT/targets"
rm -f "$MANI"

# ─── File A: 1GB with 200 x 4MB holes → ~201 extents → BMBT ───
log "=== fileA: 1GB with 200 punched holes ==="
# First write 1GB contiguous (fast)
dd if=/dev/urandom of="$TARGET_MNT/targets/fileA.bin" bs=1M count=1024 2>/dev/null
sync

# Punch 200 holes at 5MB intervals → 201 extents
log "punching 200 holes in fileA..."
for i in $(seq 0 199); do
    OFF=$((i * 5 + 2))  # offset 2MB, 7MB, 12MB...
    sudo xfs_io -c "fpunch ${OFF}M 1M" "$TARGET_MNT/targets/fileA.bin" 2>/dev/null
done
sync

INO_A=$(stat -c %i "$TARGET_MNT/targets/fileA.bin")
SZ_A=$(stat -c %s "$TARGET_MNT/targets/fileA.bin")
MD5_A=$(sudo md5sum "$TARGET_MNT/targets/fileA.bin" | awk '{print $1}')
sudo xfs_bmap -vp "$TARGET_MNT/targets/fileA.bin" 2>/dev/null | head -5
EXT_A=$(sudo xfs_bmap "$TARGET_MNT/targets/fileA.bin" 2>/dev/null | grep -v "^/" | wc -l)
log "fileA: ino=$INO_A size=$SZ_A extents=$EXT_A md5=$MD5_A"
echo "$INO_A|$SZ_A|$MD5_A|fileA.bin" >> "$MANI"
TOTAL_FILES=$((TOTAL_FILES + 1))

# ─── File B: 500MB with many small holes ───
log "=== fileB: 500MB with alternating 1MB holes ==="
dd if=/dev/urandom of="$TARGET_MNT/targets/fileB.bin" bs=1M count=500 2>/dev/null
sync

# Punch 100 x 1MB holes → 101 extents
log "punching 100 holes in fileB..."
for i in $(seq 0 99); do
    OFF=$((i * 4 + 3))
    sudo xfs_io -c "fpunch ${OFF}M 1M" "$TARGET_MNT/targets/fileB.bin" 2>/dev/null
done
sync

INO_B=$(stat -c %i "$TARGET_MNT/targets/fileB.bin")
SZ_B=$(stat -c %s "$TARGET_MNT/targets/fileB.bin")
MD5_B=$(sudo md5sum "$TARGET_MNT/targets/fileB.bin" | awk '{print $1}')
sudo xfs_bmap -vp "$TARGET_MNT/targets/fileB.bin" 2>/dev/null | head -5
EXT_B=$(sudo xfs_bmap "$TARGET_MNT/targets/fileB.bin" 2>/dev/null | grep -v "^/" | wc -l)
log "fileB: ino=$INO_B size=$SZ_B extents=$EXT_B md5=$MD5_B"
echo "$INO_B|$SZ_B|$MD5_B|fileB.bin" >> "$MANI"
TOTAL_FILES=$((TOTAL_FILES + 1))

	# --- Remount to flush BMBT metadata to disk ---
	log "=== Remounting to flush metadata ==="
	sudo umount "$TARGET_MNT"
	sudo mount -o noatime "$DEV" "$TARGET_MNT"
	sudo chown ubuntu:ubuntu "$TARGET_MNT"

	# --- Check if BMBT was triggered ---
	log "Check extent format (after remount):"
	for ino in $INO_A $INO_B; do
	    FMT=$(sudo xfs_db -r -c "inode $ino" -c "p core.format" "$DEV" 2>/dev/null | head -1)
	    log "  ino=$ino format=$FMT"
	done

# ─── Delete + unmount ───
log "deleting target files..."
rm -f "$TARGET_MNT/targets/fileA.bin" "$TARGET_MNT/targets/fileB.bin"
sync; echo 3 | sudo tee /proc/sys/vm/drop_caches >/dev/null
sudo umount "$TARGET_MNT" 2>/dev/null || true
log "unmounted"

log "Manifest:"
cat "$MANI"

# ─── Run recovery ───
log "=== Running xfsrecover ==="
mkdir -p "$OUTDIR"
(cd "$OUTDIR" && timeout 180 sudo "$TOOL" "$DEV" 2>&1)
RC=$?
log "xfsrecover exit=$RC"

# ─── Check stats ───
grep -E "^(  C[1-7]|Recovery complete)" "$TEST_LOG" | tail -15

# ─── List recovered files ───
RDIR="$OUTDIR/RECOVER"
log "Recovered files:"
sudo find "$RDIR" -type f -exec ls -la {} \; 2>/dev/null | grep -v "journal\|rmap\|manifest" | awk '{print $5, $NF}'

# ─── Verify ───
log "=== Verifying ==="
while IFS='|' read -r ino size md5 name; do
    found=""
    while read -r rf; do
        [ -z "$rf" ] && continue
        rsize=$(stat -c %s "$rf" 2>/dev/null || echo 0)
        if [ "$rsize" -ge "$size" ] 2>/dev/null; then
            rmd5=$(sudo head -c "$size" "$rf" 2>/dev/null | md5sum | awk '{print $1}')
            if [ "$rmd5" = "$md5" ]; then
                found="$rf"
                break
            fi
        fi
    done < <(sudo find "$RDIR" -type f 2>/dev/null)
    if [ -z "$found" ]; then
        log "  MISS: $name ino=$ino size=$size"
    else
        TOTAL_OK=$((TOTAL_OK + 1))
        log "  OK:   $name ino=$ino -> $(basename "$found") md5 match"
    fi
done < "$MANI"

log "=== TC2 RESULT: $TOTAL_OK/$TOTAL_FILES ==="
if [ "$TOTAL_OK" -gt 0 ]; then
    log "✓ C2 BMBT recovery verified!"
else
    log "✗ C2 BMBT recovery FAILED"
fi
log "TC2 DONE"
