#!/bin/bash
# tc_inj_agf_corrupt_levels.sh — B3b: AG-btree nlevels depth cap
#
# Coverage target: recover_scan.c walk_bno_tree, recover_rmap.c
# walk_rmap_tree, recover_refcount.c walk_refcount_tree, recover_repair.c
# collect_rmap_inodes — the RECOV_BTREE_MAXLEVEL nlevels cap added in B3b.
# Each walker recurses with `nlevels - 1`; a corrupt AGF level field
# (bnolevel/rmaplevel/refcntlevel = 65535) previously drove ~65535-deep
# recursion and exhausted the C stack.  The cap now returns early.
#
# Injection: set all three AGF level fields in AG 0 to 65535.  Assert
# recovery returns 0 (no crash, no hang) under a hard timeout.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_b3b
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1

# Populate so the AG btrees have real roots/levels.
for i in 1 2 3 4 5; do echo "data $i" > "$MNT/f_$i"; done
sync
sudo umount "$MNT"

# Inflate every AG-btree level field in AG 0.
sudo xfs_db -x -c "agf 0" -c "write bnolevel 65535" "$DEV" >/dev/null 2>&1
sudo xfs_db -x -c "agf 0" -c "write rmaplevel 65535" "$DEV" >/dev/null 2>&1
sudo xfs_db -x -c "agf 0" -c "write refcntlevel 65535" "$DEV" >/dev/null 2>&1
echo "[inj] AGF 0 levels inflated to 65535 (bno/rmap/refcount)"

# Old code: walk_bno_tree/walk_rmap_tree/walk_refcount_tree recurse ~65535
# deep -> stack overflow.  Fixed code: nlevels cap returns early.
INJ_RC=0
( cd "$OUT" && timeout 120 sudo "$TOOL" -q -r -s -P -X -o "$OUT/RECOVER" "$DEV" ) \
	> "$OUT/recover.log" 2>&1 || INJ_RC=$?
echo "[inj] xfsrecover rc=$INJ_RC (124 = timeout/stack-overflow)"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed/hung on corrupt AGF levels (rc=$INJ_RC)"; tail -20 "$OUT/recover.log"; exit 1; }

echo "[inj] PASS: B3b AG-btree nlevels cap held (no crash, no hang)"
