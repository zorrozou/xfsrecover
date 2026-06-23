#!/bin/bash
# tc_inj_multilevel_bmbt_c2.sh — C2 orphan multi-level BMBT walk (injection)
#
# Coverage target: recover_bmbt.c walk_bmbt_children internal-node path
# (XFS_BMBT_PTR_ADDR(maxrecs) [A2] + read_meta_buf(m_bsize) [A3]).
#
# A real rm + clean umount frees the BMBT blocks (root + internal + leaves)
# as orphans.  Pass 3 finds BMBT-magic free blocks; recover_bmbt_process on
# an internal block recurses through walk_bmbt_children into its leaf
# children.  We assert no crash + that BMBT-origin extents are recovered
# (exact recall isn't guaranteed on clean-rm, so this is a coverage/no-crash
# case, not a sha-match case).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_bmbt_c2
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

inj_force_multilevel_bmbt "$MNT/big.bin" $((64*1024*1024))
INO=$(inj_ino_of "$MNT/big.bin")
sync
sudo umount "$MNT"

# Assert 3-level OFFLINE (mounted xfs_db reads stale AGI/inode buffers).
inj_assert_3level_bmbt "$INO"

# Real delete: re-mount, rm, umount.  XFS frees the inode AND its BMBT
# blocks (internal + leaves) to the free-space btree.  After umount those
# BMBT blocks are orphans with stale bb_owner.  Pass 3 finds them; C2
# (recover_bmbt_process) on the internal block recurses via
# walk_bmbt_children (XFS_BMBT_PTR_ADDR [A2] + read_meta_buf [A3]).
sudo mount -o noatime "$DEV" "$MNT"
sudo rm -f "$MNT/big.bin"
sync
sudo umount "$MNT"

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }

C2CNT=$(python3 -c "import json;print(json.load(open('$OUT/RECOVER/manifest.json'))['stats']['channels']['C2_bmbt'])" 2>/dev/null || echo 0)
echo "[inj] C2_bmbt=$C2CNT (orphan BMBT blocks processed)"
[ "$C2CNT" -gt 0 ] || { echo "FAIL: C2 recovered no orphan BMBT blocks"; exit 1; }
echo "[inj] PASS: C2 walked orphan 3-level BMBT (walk_bmbt_children executed), C2_bmbt=$C2CNT"
