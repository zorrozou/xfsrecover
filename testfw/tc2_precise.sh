#!/bin/bash
# TC2-Precise: Verify C2 BMBT recovery with known data patterns
set -u
DEV=/dev/vdb1; MNT=/mnt/target
LOG() { echo "[$(date +%H:%M:%S)] $*"; }

sudo umount "$DEV" 2>/dev/null; sudo umount "$MNT" 2>/dev/null; sleep 1
LOG "=== TC2-Precise: BMBT recovery with known patterns ==="

sudo mkfs.xfs -f -m crc=1 "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$MNT"
sudo chown ubuntu:ubuntu "$MNT"

# Create a file with KNOWN pattern that will have BMBT
# Strategy: fill AG 0 with filler, then create our file in AG 1
dd if=/dev/urandom of="$MNT/filler" bs=1M count=2400 2>/dev/null  # fill AG 0

# Create a 100MB file with pattern data
python3 -c "
import sys
data = bytes([i % 256 for i in range(4096)])
for i in range(25600):  # 100MB
    sys.stdout.buffer.write(data)
" > "$MNT/pattern.bin"
sync

# Now fragment it with punches to force BMBT
for i in $(seq 0 24); do
    OFF=$((i * 4 + 1))
    sudo xfs_io -c "fpunch ${OFF}M 1M" "$MNT/pattern.bin" 2>/dev/null
done
sync

# Record extent map
INO=$(stat -c %i "$MNT/pattern.bin")
LOG "Inode: $INO"
sudo filefrag -v "$MNT/pattern.bin" 2>/dev/null | head -30

# Record extent info for verification
sudo filefrag -v "$MNT/pattern.bin" 2>/dev/null | grep "^\s*[0-9]" | while read line; do
    ext_idx=$(echo "$line" | awk -F: "{print \$1}" | tr -d " ")
    phys=$(echo "$line" | awk "{print \$4}" | tr -d ".")
    len=$(echo "$line" | awk "{print \$6}" | tr -d ":")
    [ -n "$phys" ] && echo "EXT $ext_idx: phys=$phys len=$len" >> /tmp/tc2_extents.txt
done

# Remount to flush BMBT
sudo umount "$MNT"
sudo mount -o noatime "$DEV" "$MNT"
sudo chown ubuntu:ubuntu "$MNT"

# Verify BMBT format
FMT=$(sudo xfs_db -r -c "inode $INO" -c "p core.format" "$DEV" 2>/dev/null | awk '{print $3}')
LOG "Inode format after remount: $FMT"

# Read first extent data for later comparison
FIRST_PHYS=$(head -1 /tmp/tc2_extents.txt 2>/dev/null | awk -F= '{print $2}' | awk '{print $1}')
LOG "First extent physical: $FIRST_PHYS (FSB)"
if [ -n "$FIRST_PHYS" ] && [ "$FIRST_PHYS" -gt 0 ] 2>/dev/null; then
    LOG "Data at FSB $FIRST_PHYS before delete:"
    sudo dd if="$DEV" bs=4096 skip="$FIRST_PHYS" count=1 2>/dev/null | xxd -l 48
fi

# Delete
sudo rm -f "$MNT/pattern.bin" "$MNT/filler"
sync
sudo umount "$MNT"

# Check data survival
if [ -n "$FIRST_PHYS" ] && [ "$FIRST_PHYS" -gt 0 ] 2>/dev/null; then
    LOG "Data at FSB $FIRST_PHYS after delete:"
    sudo dd if="$DEV" bs=4096 skip="$FIRST_PHYS" count=1 2>/dev/null | xxd -l 48
fi

# Run recovery
LOG "Running xfsrecover..."
OUTDIR="/mnt/work/recover_out/tc2_precise_$(date +%H%M%S)"
mkdir -p "$OUTDIR"
(cd "$OUTDIR" && timeout 180 sudo /mnt/work/xfs_recover/db/xfsrecover "$DEV" 2>&1) | grep -E "C2:|bmb_"

# Check recovered files
RDIR="$OUTDIR/RECOVER/files"
LOG "Recovered bmb files:"
sudo ls -la "$RDIR" 2>/dev/null | grep bmb | head -10 | awk '{print $5, $NF}'

# Check if any recovered file has non-zero data
if [ -d "$RDIR" ]; then
    LOG "Checking recovered data..."
    for f in "$RDIR"/bmb_*_ext0.recovered; do
        [ -f "$f" ] || continue
        sz=$(stat -c %s "$f" 2>/dev/null)
        firstbytes=$(xxd -l 32 "$f" 2>/dev/null | head -3)
        LOG "File: $(basename $f) size=$sz"
        echo "$firstbytes"
        break  # just check first one
    done
fi

rm -f /tmp/tc2_extents.txt
LOG "DONE"
