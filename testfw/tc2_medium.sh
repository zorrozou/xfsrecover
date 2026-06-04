#!/bin/bash
# TC2: C1 medium file recovery (EXTENTS format, 1MB ~ 100MB)
# T2.1: 1MB single extent
# T2.2: 10MB single extent
# T2.3: 100MB (may have multiple extents)
# T2.4: 50MB fragmented file
#
# Strategy: Create files on mounted FS, clean unmount, mark inodes as deleted
# via xfs_db (nlink=0), then run recovery. This preserves extent info.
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
TEST_LOG="$LOG_DIR/tc2_medium_${TS}.log"
OUTDIR="$RECOVER_BASE/tc2_medium_${TS}"

exec > >(tee "$TEST_LOG") 2>&1
log "========== TC2: C1 medium file recovery (1MB, 10MB, 100MB, 50MB-frag) =========="

# ─── Cleanup ───
sudo umount "$DEV" 2>/dev/null || sudo umount -l "$DEV" 2>/dev/null || true
sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 1

# ─── Phase 1: Create medium files ───
log "=== Phase 1: Creating medium test files ==="
sudo mkfs.xfs -f -m crc=1 "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$TARGET_MNT"
sudo chown ubuntu:ubuntu "$TARGET_MNT"

mkdir -p "$TARGET_MNT/med_test"

# T2.1: 1MB file
log "Creating 1MB file..."
dd if=/dev/urandom of="$TARGET_MNT/med_test/f_1m.bin" bs=1M count=1 oflag=sync 2>/dev/null

# T2.2: 10MB file
log "Creating 10MB file..."
dd if=/dev/urandom of="$TARGET_MNT/med_test/f_10m.bin" bs=1M count=10 oflag=sync 2>/dev/null

# T2.3: 100MB file
log "Creating 100MB file..."
dd if=/dev/urandom of="$TARGET_MNT/med_test/f_100m.bin" bs=1M count=100 oflag=sync 2>/dev/null

# T2.4: Fragmented file - deferred to separate test (tc4_frag.sh)

sync
sudo xfs_freeze -f "$TARGET_MNT" 2>/dev/null
sudo xfs_freeze -u "$TARGET_MNT" 2>/dev/null
sync

# Record all test file info and hashes
log ""
log "Target files:"
INO_LIST="/tmp/tc2_inodes_${TS}.txt"
> "$INO_LIST"
for f in "$TARGET_MNT"/med_test/f_*.bin; do
    [ -f "$f" ] || continue
    fname=$(basename "$f")
    ino=$(stat -c %i "$f")
    sz=$(stat -c %s "$f")
    # Get extent count
    exts=$(sudo xfs_bmap -vp "$f" 2>/dev/null | grep -c '^\s')
    [ -z "$exts" ] && exts="?"
    log "  $fname  ino=$ino  size=$sz  extents=$exts"
    echo "$ino $fname $sz $exts" >> "$INO_LIST"
done

ORIG_HASHES="/tmp/tc2_orig_hashes_${TS}.txt"
(cd "$TARGET_MNT" && sha256sum med_test/f_*.bin) > "$ORIG_HASHES"
log ""
log "Original hashes:"
cat "$ORIG_HASHES"

# ─── Phase 2: Clean unmount + mark inodes deleted ───
log ""
log "=== Phase 2: Unmount + mark inodes deleted via xfs_db ==="
sudo umount "$TARGET_MNT"

while IFS=' ' read -r ino fname sz extcount; do
    log "Marking inode $ino ($fname, ${sz}B, ${extcount} extents) as deleted (nlink=0)..."
    sudo xfs_db -x -c "inode $ino" -c "write core.nlinkv2 0" "$DEV" 2>/dev/null
done < "$INO_LIST"

# Verify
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
(cd "$OUTDIR" && timeout 300 sudo "$TOOL" "$DEV" 2>&1)

# ─── Phase 4: Verify recovered files ───
log ""
log "=== Phase 4: Verifying recovered files ==="
RDIR="$OUTDIR/RECOVER"

if [ ! -d "$RDIR/files" ]; then
    die "TC2 FAIL: No RECOVER/files directory"
fi

VERIFIED=0
FOUND=0

log "C1 recovered files:"
ls -lhS "$RDIR/files/" 2>/dev/null | while read line; do
    log "  $line"
done

for rf in "$RDIR"/files/*.recovered; do
    [ -f "$rf" ] || continue
    FOUND=$((FOUND + 1))
    rname=$(basename "$rf")
    rsize=$(stat -c %s "$rf" 2>/dev/null)
    rsha=$(sha256sum "$rf" 2>/dev/null | awk '{print $1}')

    log ""
    log "Checking: $rname (size=$rsize)"

    # Match by sha256
    OLINE=$(grep "$rsha" "$ORIG_HASHES" 2>/dev/null)
    if [ -n "$OLINE" ]; then
        ONAME=$(echo "$OLINE" | awk '{print $2}' | sed 's|med_test/||')
        OSIZE=$(stat -c %s "$TARGET_MNT/med_test/$ONAME" 2>/dev/null || echo "?")
        log "  ✓ SHA256 MATCH: $ONAME (expected size=$OSIZE)"
        VERIFIED=$((VERIFIED + 1))

        # Check extent count from C1 log
        rino=$(echo "$rname" | cut -d_ -f1)
        C1LINE=$(grep "C1: ino=$rino " "$TEST_LOG" 2>/dev/null)
        log "  C1: $C1LINE"

        # Find original extent count
        OEXTS=$(grep "^$rino " "$INO_LIST" 2>/dev/null | awk '{print $4}')
        if [ -n "$C1LINE" ] && [ -n "$OEXTS" ]; then
            RNEXTS=$(echo "$C1LINE" | grep -o 'nextents=[0-9]\+' | grep -o '[0-9]\+')
            if [ "$RNEXTS" = "$OEXTS" ]; then
                log "  ✓ Extent count match: $RNEXTS"
            else
                log "  ⚠ Extent count: recovered=$RNEXTS original=$OEXTS"
            fi
        fi
    else
        log "  ✗ No sha256 match"
    fi
done

log ""
grep -A15 "Recovery complete" "$TEST_LOG" | tail -16

if [ "$VERIFIED" -ge 1 ]; then
    log "TC2 PASS: $VERIFIED / $FOUND files verified by sha256"
else
    log "TC2 FAIL: 0 / $FOUND files verified"
fi

log "TC2 DONE"
