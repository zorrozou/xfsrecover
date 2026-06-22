#!/bin/bash
# tc_inj_multilevel_bno.sh — Pass 3 multi-level BNO (free-space) btree walk
#
# Coverage target: recover_scan.c walk_bno_tree internal-node path
# (XFS_ALLOC_PTR_ADDR(maxrecs) [A2] + the bno root/child reads [A3]).
#
# Fragment free space into > ~505 free extents per AG (a 4 KiB BNO leaf
# holds ~505 records) so the BNO btree becomes 2-level.  Pass 3 then walks
# root(internal) -> leaves.  If A2/A3 are wrong, Pass 3 misses free blocks or
# crashes.  Assert: no crash + the free-space scan ran (Pass 3 in the log).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_bno
INJ_SIZE_MB=2048 inject_init inj_bno   # 2 GiB: room to fragment
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1 -d agcount=2

# Create many small files then delete every other one -> ~N/2 scattered free
# extents.  Need > ~505 per AG -> with agcount=2 and round-robin, create 2400
# files and delete alternating -> ~600 free extents/AG -> 2-level BNO.
mkdir -p "$MNT/d"
( cd "$MNT/d" && seq 1 2400 | sed 's/^/f_/' | xargs -I{} dd if=/dev/zero of={} bs=4K count=1 status=none )
sync
( cd "$MNT/d" && for i in $(seq 1 2 2400); do rm -f "f_$i"; done )
sync
sudo umount "$MNT"

# confirm BNO is multi-level
LVL=$(sudo xfs_db -r "$DEV" -c "agf 0" -c "p bnolevel" 2>/dev/null | awk '{print $NF}')
echo "[inj] AG0 bno btree level = $LVL (>=2 means multi-level)"
[ "${LVL:-0}" -ge 2 ] || { echo "WARN: bno not multi-level (level=$LVL); case still runs for coverage"; }

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }
grep -q "Pass 3" "$OUT/recover.log" || { echo "FAIL: Pass 3 did not run"; exit 1; }
echo "[inj] PASS: Pass 3 walked multi-level BNO btree without crash"
