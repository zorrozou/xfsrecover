#!/bin/bash
# tc_inj_v4_compat.sh — R3 V4 (pre-CRC) XFS compatibility
#
# Coverage target: the V4 code paths across the engine.  mkfs.xfs -m crc=0
# produces a V4 fs (di_version 1/2 inodes, dir2 magic, attr leaf V4, no
# rmapbt/reflink, AGFL without CRC header).  The tool must not crash, must
# not emit false-positive carve files (the pgwal/pgheap validators tightened
# in R3), and must parse ftype-bearing dir2 entries correctly.
#
# Key R3 fix verified here: directory entry size is gated on the sb FTYPE
# feature, not on CRC — a V4 fs with ftype=1 (mkfs default) has dir2 magic
# BUT filetype bytes in each entry.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
MNT=${XFSR_BASE:-/mnt/work}/inj_v4_mnt
IMG=${XFSR_BASE:-/mnt/work}/inj_v4.img
sudo mkdir -p "$MNT"
sudo rm -f "$IMG"; truncate -s 512M "$IMG"
LO=$(sudo losetup -f --show "$IMG")

# V4 filesystem (no CRC).  mkfs default still sets ftype=1.
sudo mkfs.xfs -f -m crc=0 "$LO" >/dev/null 2>&1
sudo mount -o noatime "$LO" "$MNT"
sudo chown "$(id -u):$(id -g)" "$MNT"
# A directory with enough entries to be block-format (exercises C3 dir2 path).
mkdir -p "$MNT/d"
for i in $(seq 1 40); do echo "content $i" > "$MNT/d/file_$i"; done
ln -s /target/path "$MNT/d/alink"
dd if=/dev/urandom of="$MNT/d/big.bin" bs=1M count=4 2>/dev/null
# xattr (exercises C7 attr-leaf V4 path on the inode's attr fork).
setfattr -n user.r3v4 -v "v4-marker" "$MNT/d/big.bin" 2>/dev/null || true
sudo sync
sudo rm -rf "$MNT/d"
sudo sync
sudo umount "$MNT"

OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_v4; sudo rm -rf "$OUT"; mkdir -p "$OUT"
sudo "$TOOL" -q -r -s -P -X -o "$OUT/RECOVER" "$LO" >"$OUT/log" 2>&1
RC=$?
echo "rc=$RC"

pass=0; fail=0
check() { if [ "$1" = "$2" ]; then echo "[inj] PASS: $3"; pass=$((pass+1)); else echo "[inj] FAIL: $3 ($1 != $2)"; fail=$((fail+1)); fi; }

# 1. No crash.
check 0 $RC "V4: tool exits cleanly (rc=0)"

# 2. No false-positive carve files (pgwal/pgheap tightened validators).
nbad=$(sudo find "$OUT/RECOVER/files/" -name 'carve_*_pgwal.pgwal' -o -name 'carve_*_pgheap.pgheap' 2>/dev/null | wc -l)
check 0 $nbad "V4: no false-positive pgwal/pgheap carve (got $nbad)"

# (V4+ftype dir-entry parsing is covered deterministically by
#  tc_inj_v4_dir_ftype.sh — rm'ing a real dir shrinks it to sf and leaves
#  no orphaned data block, so we don't assert C3>0 here.)

sudo losetup -d "$LO" 2>/dev/null || true
sudo rm -f "$IMG"
echo "[inj] v4-compat: $pass passed, $fail failed"
[ "$fail" -eq 0 ] || exit 1
echo "[inj] PASS: R3 V4 pre-CRC compatibility"
