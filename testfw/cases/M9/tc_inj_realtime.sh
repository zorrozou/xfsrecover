#!/bin/bash
# tc_inj_realtime.sh — D4: realtime device recovery
#
# Coverage target: init.c -T (rtdev open) + recover_inode.c is_rt (di_flags
# XFS_DIFLAG_REALTIME) + recover_correlate.c recover_output_inode rt branch
# (read extents from rtdev_fd at rtextent offset).
#
# Build a data + realtime XFS, create a realtime file, nlink-zero it so C1
# recovers it, then recover WITH -T <rtdev>.  Assert the recovered file's
# size and sha256 match the original (proves extents were read from the rt
# device, not the data device).
set -eu

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
DATA_IMG=/tmp/d4_data.img; RT_IMG=/tmp/d4_rt.img
truncate -s 1G "$DATA_IMG"; truncate -s 500M "$RT_IMG"
DEV=$(sudo losetup -f --show "$DATA_IMG")
RT=$(sudo losetup -f --show "$RT_IMG")
MNT=/tmp/d4_mnt; OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_d4
sudo rm -rf "$OUT"; mkdir -p "$OUT" "$MNT"
trap 'sudo umount -f "$MNT" 2>/dev/null || true; sudo losetup -d "$DEV" 2>/dev/null; sudo losetup -d "$RT" 2>/dev/null; rm -f "$DATA_IMG" "$RT_IMG"' EXIT

sudo mkfs.xfs -f -m crc=1 -r rtdev=$RT "$DEV" >/dev/null 2>&1
sudo mount -o rtdev=$RT "$DEV" "$MNT"; sudo chown "$(id -u):$(id -g)" "$MNT"
touch "$MNT/rtfile"
xfs_io -c "extsize 64k" -c "chattr +x" -c "pwrite 0 256k" "$MNT/rtfile" >/dev/null 2>&1
INO=$(stat -c %i "$MNT/rtfile")
ORIG_SHA=$(sha256sum "$MNT/rtfile" | awk '{print $1}')
echo "[inj] rt_ino=$INO sha=$ORIG_SHA"
sync; sudo umount "$MNT"

# nlink-zero the rt inode so C1 recovers it (DEL_HIGH).
sudo xfs_db -x -c "inode $INO" -c "write core.nlinkv2 0" "$DEV" >/dev/null 2>&1
echo "[inj] zeroed nlink on rt ino $INO"

# Recover WITH -T <rtdev> so rt extents come from the realtime device.
RC=0
( cd "$OUT" && sudo "$TOOL" -q -r -s -P -X -T "$RT" -o "$OUT/RECOVER" "$DEV" ) \
	> "$OUT/recover.log" 2>&1 || RC=$?
echo "[inj] rc=$RC"
[ "$RC" -eq 0 ] || { echo "FAIL: crashed"; tail -15 "$OUT/recover.log"; exit 1; }

RECOV=$(sudo find "$OUT/RECOVER/files" -name "${INO}_*.recovered" | head -1)
[ -n "$RECOV" ] || { echo "FAIL: rt inode not recovered"; exit 1; }
RSIZE=$(sudo stat -c %s "$RECOV")
RSHA=$(sudo sha256sum "$RECOV" | awk '{print $1}')
echo "[inj] recovered size=$RSIZE sha=$RSHA"
[ "$RSIZE" = "262144" ] || { echo "FAIL: size $RSIZE != 262144"; exit 1; }
[ "$RSHA" = "$ORIG_SHA" ] || { echo "FAIL: sha mismatch (rt extents not read from rtdev?)"; exit 1; }

echo "[inj] PASS: D4 realtime file recovered from rt device (size + sha match)"
