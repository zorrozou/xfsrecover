#!/bin/bash
# tc_M32_multilevel_inobt.sh — multi-level btree traversal (plan A2+A3)
#
# Forces a 2-level inode-allocation btree (inobt) and asserts the recovery
# Pass-2 walk reaches every inode chunk.  A single-level inobt never reads
# an internal node, so it cannot detect the A2/A3 regression; a 2-level
# inobt requires XFS_INOBT_PTR_ADDR(maxrecs) [A2] and read_meta_buf(m_bsize)
# [A3] to descend from the root into the leaf level.
#
# If A3 read 0-length (the old m_bsize >> BBSHIFT = 0 bug), every child
# read returns NULL and the walk skips ALL chunks under internal nodes ->
# inodes_total collapses to ~0.  If A2 passes nrecs instead of maxrecs,
# child pointers are read from the wrong offset -> garbage/missed chunks.
# Either way the assertion inodes_total >= NFILES fails.  So this test
# deterministically isolates A2+A3 correctness on the inobt path.
#
# Scenario:
#   1. mkfs with agcount=1 (concentrate all inodes in one AG) + mount
#   2. create 20000 empty files -> ~313 inode chunks > 251 -> 2-level inobt
#   3. xfs_db confirms inobt levels > 1
#   4. clean umount
#   5. xfsrecover -q -r -s -P  (Pass 2 walks the 2-level inobt)
#   6. assert exit 0 AND inodes_total >= 20000
set -eu

DEV=${DEV_TINY:-/dev/vdb1}
_dev_ok=0
if [ -n "${ALLOWED_DEVS:-}" ]; then
    for _d in $ALLOWED_DEVS; do [ "$_d" = "$DEV" ] && _dev_ok=1; done
else
    [[ "$DEV" =~ ^/dev/vdb[1-5]$ ]] && _dev_ok=1
    [[ "$DEV" =~ ^/dev/loop[0-9]+$ ]] && _dev_ok=1
fi
[ "$_dev_ok" = 1 ] || { echo "device $DEV not allowed"; exit 99; }

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
MNT=${TARGET_MNT:-${XFSR_BASE:-/mnt/work}/target_m32}
OUT=${OUT:-${RECOVER_BASE:-${XFSR_BASE:-/mnt/work}/recover_out}/M32}
NFILES=${NFILES:-60000}
# xfsrecover runs as root, so its RECOVER/ output is root-owned; use sudo
# to clean a previous run's output (a plain rm -rf fails with EACCES and,
# under set -e, aborts the case before it starts).
sudo rm -rf "$OUT"; mkdir -p "$OUT" "$MNT"
cleanup() { sudo umount -f "$MNT" 2>/dev/null || sudo umount -l "$MNT" 2>/dev/null || true; }
trap cleanup EXIT

echo "[M32] mkfs agcount=2 (concentrate inodes -> 2-level inobt) + mount $DEV"
sudo mkfs.xfs -f -m crc=1,reflink=1,rmapbt=1,finobt=1 -d agcount=2 "$DEV" >/dev/null
sudo mount -o noatime "$DEV" "$MNT"
sudo chown "$(id -u):$(id -g)" "$MNT"

echo "[M32] create $NFILES empty files (concentrated in AG0 => 2-level inobt)"
mkdir -p "$MNT/d"
( cd "$MNT/d" && seq 1 "$NFILES" | sed 's/^/f_/' | xargs touch )
sync

sudo umount "$MNT"; trap - EXIT

echo "[M32] confirm inobt is multi-level (offline xfs_db reads committed AGI)"
LEVEL=$(sudo xfs_db -r "$DEV" -c "agi 0" -c "p level" 2>/dev/null | awk '{print $NF}')
echo "[M32] AG0 inobt root level = $LEVEL (>=2 means multi-level)"
[ "${LEVEL:-0}" -ge 2 ] || { echo "FAIL: inobt not multi-level (level=$LEVEL); cannot exercise A2/A3"; exit 1; }

echo "[M32] run xfsrecover (Pass 2 walks 2-level inobt; -P -X skip slow phys/seg scans)"
rc=0
( cd "$OUT" && sudo "$TOOL" -q -r -s -P -X -o "$OUT/RECOVER" "$DEV" ) > "$OUT/recover.log" 2>&1 || rc=$?
echo "[M32] xfsrecover exit = $rc"
[ "$rc" -eq 0 ] || { echo "FAIL: xfsrecover crashed (rc=$rc)"; tail -20 "$OUT/recover.log"; exit 1; }

TOTAL=$(python3 -c "import json; print(json.load(open('$OUT/RECOVER/manifest.json'))['stats']['inodes_total'])" 2>/dev/null || echo 0)
echo "[M32] inodes_total = $TOTAL (expected >= $NFILES)"
[ "$TOTAL" -ge "$NFILES" ] || {
    echo "FAIL: inodes_total=$TOTAL < $NFILES -- multi-level inobt walk missed chunks (A2/A3 regression)"
    exit 1
}
echo "[M32] PASS: 2-level inobt fully traversed, inodes_total=$TOTAL >= $NFILES"
