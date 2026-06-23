#!/bin/bash
# tc_inj_btree_bad_ptrs.sh — B2: btree child-pointer bounds validation
#
# Coverage target: the btree_agbino_in_ag / btree_fsbno_valid guards (B2)
# in recover_scan.c (inobt + bno), recover_rmap.c, recover_refcount.c,
# recover_repair.c, recover_bmbt.c, recover_inode.c.  A corrupt child
# pointer (0, or >= sb_agblocks) is now skipped before XFS_AGB_TO_DADDR +
# read_meta_buf, instead of being followed into a garbage/wrong block.
#
# Injection: build a 2-level BNO btree, then set the root's first child
# pointer to 0 (NULL) and its second to an out-of-range agbno.  Assert
# recovery returns 0 and Pass 3 still runs (the remaining valid children
# are walked; the bad ones are skipped).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=2048 inject_init inj_b2
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1 -d agcount=2

# Fragment free space into a 2-level BNO btree (as in tc_inj_multilevel_bno).
mkdir -p "$MNT/d"
( cd "$MNT/d" && seq 1 2400 | sed 's/^/f_/' | xargs -I{} dd if=/dev/zero of={} bs=4K count=1 status=none )
sync
( cd "$MNT/d" && for i in $(seq 1 2 2400); do rm -f "f_$i"; done )
sync
sudo umount "$MNT"

LVL=$(sudo xfs_db -r "$DEV" -c "agf 0" -c "p bnolevel" 2>/dev/null | awk '{print $NF}')
echo "[inj] AG0 bno level=$LVL"
[ "${LVL:-0}" -ge 2 ] || { echo "WARN: bno not multi-level; case still runs"; }

# Corrupt the bno root's child pointers: ptr[1]=0 (NULL), ptr[2]=huge.
sudo xfs_db -x -c "agf 0" -c "addr bnoroot" -c "write ptrs[1] 0" "$DEV" >/dev/null 2>&1
sudo xfs_db -x -c "agf 0" -c "addr bnoroot" -c "write ptrs[2] 4294967295" "$DEV" >/dev/null 2>&1
echo "[inj] bno root ptr[1]=0 ptr[2]=0xffffffff (out of range)"

INJ_RC=0
( cd "$OUT" && timeout 120 sudo "$TOOL" -q -r -s -P -X -o "$OUT/RECOVER" "$DEV" ) \
	> "$OUT/recover.log" 2>&1 || INJ_RC=$?
echo "[inj] xfsrecover rc=$INJ_RC (124 = timeout/crash)"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed/hung on corrupt bno pointers (rc=$INJ_RC)"; tail -20 "$OUT/recover.log"; exit 1; }
grep -q "Pass 3" "$OUT/recover.log" || { echo "FAIL: Pass 3 did not run"; exit 1; }

echo "[inj] PASS: B2 bad child pointers skipped (no crash, Pass 3 ran)"
