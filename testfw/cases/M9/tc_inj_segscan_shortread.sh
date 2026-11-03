#!/bin/bash
# tc_inj_segscan_shortread.sh — A5 segscan short-read infinite-loop guard
#
# Coverage target: the new guard in recover_segscan.c that advances fsb
# when a pread returns 0 < got < bsize (plan A5).  Without it, got_blocks =
# got/bsize = 0 and `fsb += 0` loops forever on the same partial block.
#
# Trigger: mkfs on a 512 MiB image (sb_dblocks = 131072), then truncate the
# image to sb_dblocks*bsize - 2048 (a non-block-multiple).  The on-disk sb
# still claims 131072 blocks, so Pass 8 reads past the real device end; the
# last pread returns 2048 bytes (< 4096) -> got_blocks = 0 -> infinite loop
# without the guard.  PASS = completes under the timeout.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
IMG=${XFSR_BASE:-/mnt/work}/inj_seg.img
sudo rm -f "$IMG"
truncate -s 512M "$IMG"
LO=$(sudo losetup -f --show "$IMG")
sudo mkfs.xfs -f -m crc=1,reflink=1,rmapbt=1,finobt=1 "$LO" >/dev/null 2>&1
# Shrink the image by a non-block-multiple so the last pread is short.
sudo losetup -d "$LO"
NEW=$(( 512 * 1024 * 1024 - 2048 ))
truncate -s "$NEW" "$IMG"
LO=$(sudo losetup -f --show "$IMG")

OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_seg; sudo rm -rf "$OUT"; mkdir -p "$OUT"
# Pass 8 (segscan) must run: -P skips phys scan, but NOT segscan.
# The device is shorter than the filesystem, so a completed run exits 2.
rc=0
timeout 90 sudo "$TOOL" -q -r -s -P -o "$OUT/RECOVER" "$LO" > "$OUT/recover.log" 2>&1 || rc=$?
sudo losetup -d "$LO" 2>/dev/null
echo "[inj] xfsrecover rc=$rc (124 = timeout/infinite-loop)"
[ "$rc" -eq 2 ] || { echo "FAIL: did not complete (rc=$rc; segscan short-read loop?)"; tail -5 "$OUT/recover.log"; exit 1; }
grep -q "shorter than the filesystem" "$OUT/recover.log" || { echo "FAIL: short device not reported"; exit 1; }
echo "[inj] PASS: A5 segscan short-read guard prevented the infinite loop"
