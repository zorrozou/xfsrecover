#!/bin/bash
# Quick verify: does C2 work when metadata is properly flushed?
set -u
DEV=/dev/vdb1
MNT=/mnt/target
LOG() { echo "[$(date +%H:%M:%S)] $*"; }

sudo umount "$DEV" 2>/dev/null; sudo umount "$MNT" 2>/dev/null; sleep 1

for crc in 0 1; do
    LOG "=== V$([ $crc -eq 1 ] && echo 5 || echo 4): crc=$crc ==="
    sudo mkfs.xfs -f -m crc=$crc -m rmapbt=0 "$DEV" >/dev/null 2>&1
    sudo mount -o noatime "$DEV" "$MNT"
    sudo chown ubuntu:ubuntu "$MNT"

    # Create fragmented file
    dd if=/dev/urandom of="$MNT/test.bin" bs=1M count=100 2>/dev/null
    for i in $(seq 0 24); do
        OFF=$((i * 4 + 1))
        sudo xfs_io -c "fpunch ${OFF}M 1M" "$MNT/test.bin" 2>/dev/null
    done
    sync

    # Force metadata flush: remount
    sudo umount "$MNT"
    sudo mount -o noatime "$DEV" "$MNT"

    INO=$(stat -c %i "$MNT/test.bin")
    FMT=$(sudo xfs_db -r -c "inode $INO" -c "p core.format" "$DEV" 2>/dev/null)
    LOG "  Before delete — ino=$INO $FMT"

    # Delete + unmount
    sudo rm -f "$MNT/test.bin"
    sync
    sudo umount "$MNT"
    sync

    # Run xfsrecover
    OUT="/mnt/work/recover_out/tc2_v$([ $crc -eq 1 ] && echo 5 || echo 4)"
    sudo rm -rf "$OUT"
    mkdir -p "$OUT"
    LOG "  Running xfsrecover..."
    (cd "$OUT" && sudo /mnt/work/xfs_recover/db/xfsrecover "$DEV" 2>&1) | grep -E "C2 \(bmbt\):|C6 \(carve\):"
done

LOG "DONE"
