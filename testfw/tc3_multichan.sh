#!/bin/bash
# TC3: Multi-channel recovery test (C2 BMBT + C3 dir + C7 symlink/xattr)
# Properly flushes metadata before deletion so orphan blocks survive
set -u

WORK=${WORK:-/mnt/work}
TARGET_MNT=${TARGET_MNT:-/mnt/target}
LOG_DIR=${LOG_DIR:-$WORK/logs}
RECOVER_BASE=${RECOVER_BASE:-$WORK/recover_out}
TOOL=${TOOL:-$WORK/xfs_recover/db/xfsrecover}

die() { echo "[FATAL] $*" >&2; exit 1; }
log() { echo "[$(date +%H:%M:%S)] $*"; }

TS=$(date +%Y%m%d_%H%M%S)
TEST_LOG="$LOG_DIR/tc3_multi_${TS}.log"
OUTDIR="$RECOVER_BASE/tc3_multi_${TS}"

exec > >(tee "$TEST_LOG") 2>&1
log "========== TC3: Multi-channel recovery (C2+C3+C7) =========="

DEV=/dev/vdb1

sudo umount "$DEV" 2>/dev/null || sudo umount -l "$DEV" 2>/dev/null || true
sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 1

# ─── Setup V5 XFS ───
sudo mkfs.xfs -f -m crc=1 -m rmapbt=1 "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$TARGET_MNT" || die "mount failed"
sudo chown ubuntu:ubuntu "$TARGET_MNT"
log "mounted $DEV"

# ─── 1. Create directory with files ───
log "=== Creating directory structure ==="
mkdir -p "$TARGET_MNT/docs" "$TARGET_MNT/media" "$TARGET_MNT/code"
echo "hello world from XFS recovery test" > "$TARGET_MNT/docs/readme.txt"
dd if=/dev/urandom of="$TARGET_MNT/docs/data.bin" bs=1K count=100 2>/dev/null
dd if=/dev/urandom of="$TARGET_MNT/media/photo.bin" bs=1M count=50 2>/dev/null
echo '#!/bin/bash' > "$TARGET_MNT/code/script.sh"
echo 'echo "recovered!"' >> "$TARGET_MNT/code/script.sh"
chmod +x "$TARGET_MNT/code/script.sh"

# ─── 2. Create BMBT file (fragmented) ───
log "=== Creating fragmented BMBT file ==="
dd if=/dev/urandom of="$TARGET_MNT/media/video.bin" bs=1M count=100 2>/dev/null
for i in $(seq 0 24); do
    OFF=$((i * 4 + 1))
    sudo xfs_io -c "fpunch ${OFF}M 1M" "$TARGET_MNT/media/video.bin" 2>/dev/null
done

# ─── 3. Create symlink ───
log "=== Creating symlink ==="
ln -s /tmp/recovered_target "$TARGET_MNT/docs/link_to_tmp"
echo "this is a symlink target" > "$TARGET_MNT/docs/actual_target"

# ─── 4. Set xattr ───
log "=== Setting xattr ==="
setfattr -n user.recovery_test -v "important_metadata_value" "$TARGET_MNT/docs/data.bin" 2>/dev/null || log "  (xattr not supported, skipping)"

# ─── Record metadata ───
log "=== Recording file metadata ==="
find "$TARGET_MNT" -type f | while read f; do
    ino=$(stat -c %i "$f" 2>/dev/null)
    sz=$(stat -c %s "$f" 2>/dev/null)
    md5=$(md5sum "$f" 2>/dev/null | awk '{print $1}')
    log "  ino=$ino size=$sz md5=$md5 name=$(basename $f)"
done

sync

# ─── CRITICAL: Remount to flush metadata to disk ───
log "=== Remounting to flush metadata ==="
sudo umount "$TARGET_MNT"
sudo mount -o noatime "$DEV" "$TARGET_MNT"
sudo chown ubuntu:ubuntu "$TARGET_MNT"

# Verify BMBT format
INO_VIDEO=$(stat -c %i "$TARGET_MNT/media/video.bin" 2>/dev/null)
FMT=$(sudo xfs_db -r -c "inode $INO_VIDEO" -c "p core.format" "$DEV" 2>/dev/null)
log "  video.bin ino=$INO_VIDEO $FMT"

# ─── Build manifest for verification ───
MANI=$(mktemp)
find "$TARGET_MNT" -type f | while read f; do
    ino=$(stat -c %i "$f" 2>/dev/null)
    sz=$(stat -c %s "$f" 2>/dev/null)
    md5=$(md5sum "$f" 2>/dev/null | awk '{print $1}')
    echo "$ino|$sz|$md5|$(basename $f)" >> "$MANI"
done

log "Manifest:"
cat "$MANI"

# ─── Delete everything ───
log "=== Deleting all files ==="
rm -rf "$TARGET_MNT"/*
sync
sudo umount "$TARGET_MNT"
log "unmounted"

# ─── Run recovery ───
log "=== Running xfsrecover ==="
mkdir -p "$OUTDIR"
(cd "$OUTDIR" && timeout 180 sudo "$TOOL" "$DEV" 2>&1) | grep -E "^(  C[1-7]|Recovery complete|  Inodes|  Files|  Extents|  Blocks|  Bytes|  ──)"
RC=$?
log "xfsrecover exit=$RC"

# Show full stats
grep -E "^(  C[1-7]|Recovery complete|  Inodes|  Files|  Extents|  Blocks|  Bytes|  ──)" "$TEST_LOG"

# ─── Check recovered files ───
RDIR="$OUTDIR/RECOVER"
log ""
log "=== Recovered files ==="
sudo find "$RDIR" -type f 2>/dev/null | while read rf; do
    sz=$(stat -c %s "$rf" 2>/dev/null)
    echo "  $(basename $rf) size=$sz"
done | head -30

# ─── C3 verification: check directory entry correlation ───
log ""
log "=== C3 dir entry check ==="
DIR_COUNT=$(grep -c "dir_add_name\|C3: dir block" "$TEST_LOG" 2>/dev/null || echo 0)
log "C3 dir entries extracted: see manifest.json in output"

# ─── Verify recovered data ───
log ""
log "=== Verifying recovered data ==="
OK=0
TOTAL=0
while IFS='|' read -r ino size md5 name; do
    TOTAL=$((TOTAL + 1))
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
        log "  MISS: $name (ino=$ino size=$size)"
    else
        OK=$((OK + 1))
        log "  OK:   $name -> $(basename "$found")"
    fi
done < "$MANI"

log "=== TC3 RESULT: $OK/$TOTAL recovered ==="
rm -f "$MANI"
log "TC3 DONE"
