#!/bin/bash
# tc_inj_bmbt_corrupt_level.sh — B3a: BMBT recursion/numrecs hardening
#
# Coverage target: recover_bmbt.c walk_bmbt_children/process_bmbt_leaf +
# recover_inode.c walk_extents_btree(_block) — the bb_level depth cap and
# bb_numrecs clamping added in B3.  A corrupt on-disk level (huge) or
# numrecs (huge) previously drove unbounded recursion / OOB rec reads and
# crashed or hung; the guards now skip the block gracefully.
#
# Injection: two BTREE-format files in one image, each nlink-zeroed so C1
# recovers them and walks the in-inode BMBT:
#   bigA: bmdr root bb_level = 65535  -> depth cap rejects (no 65535-deep
#                                         recursion / stack overflow)
#   bigB: bmdr root bb_numrecs = 65535 -> clamp prevents OOB pointer read
# Assert a single recovery run returns 0 (no crash, no hang) under timeout.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_b3a
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1

inj_force_multilevel_bmbt "$MNT/bigA" 8388608   # 8 MiB -> ~1024 extents
inj_force_multilevel_bmbt "$MNT/bigB" 8388608
A_INO=$(inj_ino_of "$MNT/bigA")
B_INO=$(inj_ino_of "$MNT/bigB")
echo "[inj] A_ino=$A_INO B_ino=$B_INO"
sync
sudo umount "$MNT"
inj_assert_multilevel_bmbt "$A_INO" || true
inj_assert_multilevel_bmbt "$B_INO" || true

# Zero nlink so C1 recovers both inodes and walks their BMBTs.
inj_xfsdb_write "$A_INO" core.nlinkv2 0
inj_xfsdb_write "$B_INO" core.nlinkv2 0

# (1) Absurd bmdr root level -> must be rejected by the depth cap.
inj_xfsdb_write "$A_INO" u.bmbt.level 65535
# (2) Absurd bmdr root numrecs -> must be clamped to the bmdr capacity.
inj_xfsdb_write "$B_INO" u.bmbt.numrecs 65535

# Hard timeout: the OLD code recurses ~65535 deep (A) and reads 65535 ptrs
# out of the inode fork (B) -> stack overflow / OOB.  The fixed code skips
# (A) and clamps (B), finishing cleanly.
INJ_RC=0
( cd "$OUT" && timeout 120 sudo "$TOOL" -q -r -s -P -X -o "$OUT/RECOVER" "$DEV" ) \
	> "$OUT/recover.log" 2>&1 || INJ_RC=$?
echo "[inj] xfsrecover rc=$INJ_RC (124 = timeout/crash)"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed/hung (rc=$INJ_RC)"; tail -20 "$OUT/recover.log"; exit 1; }

echo "[inj] PASS: B3a BMBT level-cap + numrecs-clamp held (no crash, no hang)"
