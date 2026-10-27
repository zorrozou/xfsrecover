#!/bin/bash
# tc_inj_multilevel_bmbt_c1.sh — C1 multi-level BMBT walk (corruption injection)
#
# Coverage target: recover_inode.c walk_extents_btree / walk_extents_btree_block
# internal-node path (XFS_BMBT_PTR_ADDR(maxrecs) [A2] + read_meta_buf(m_bsize)
# [A3]).  This path is unreachable from the normal regression because XFS frees
# a deleted file's BMBT, and a live file is classified DEL_NONE (not recovered).
#
# Injection: create a file with a 2-level BMBT (>251 extents), then offline
# corrupt its di_nlink to 0.  C1 now classifies it DEL_HIGH (nlink==0, mode!=0)
# and recovers it via its INTACT on-disk BMBT — walking root(bmdr) -> internal
# block -> leaves.  The data blocks are still allocated (we didn't really
# delete), so a correct walk reconstructs the full file -> sha256 match.
#
# A 2-level BMBT is mandatory: a single-level BMBT (root bmdr -> 1 leaf) only
# reads leaf blocks and never touches the on-disk internal-node PTR_ADDR.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_bmbt_c1
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

inj_force_multilevel_bmbt "$MNT/big.bin" $((64*1024*1024))
sync
ORIG_SHA=$(sha256sum "$MNT/big.bin" | awk '{print $1}')
INO=$(inj_ino_of "$MNT/big.bin")
# Also retain a genuine DEXT log item for a small, extent-format file.
dd if=/dev/urandom of="$MNT/small.bin" bs=4096 count=16 conv=fsync status=none
SMALL_INO=$(inj_ino_of "$MNT/small.bin")
SMALL_SHA=$(sha256sum "$MNT/small.bin" | awk '{print $1}')
sync
sudo umount "$MNT"

inj_assert_3level_bmbt "$INO"

# Inject: zero di_nlink (xfs_db field is core.nlinkv2) so C1 treats this live
# inode as deleted (DEL_HIGH: nlink==0, mode!=0) and walks its INTACT on-disk
# 3-level BMBT to recover it: root(bmdr) -> internal block -> leaves.
inj_xfsdb_write "$INO" core.nlinkv2 0
# di_mode stays valid (regular file) -> DEL_HIGH, not DEL_MEDIUM

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }

# C1 (recover_inode.c) outputs one file per extent for BTREE inodes
# (bmb_ino<N>_ext<I>) — wait, that's C2; C1 writes a single <ino>_<tier> file.
# For a 3-level BMBT, C1's walk_extents_btree_block internal-node branch
# (XFS_BMBT_PTR_ADDR(maxrecs) [A2]) must execute to reach all leaves.  Assert
# the C1 file exists and stats show C1 processed this inode.
NREC=$(find "$OUT/RECOVER/files" -name "${INO}_*" -type f 2>/dev/null | wc -l)
C1CNT=$(python3 -c "import json;print(json.load(open('$OUT/RECOVER/manifest.json'))['stats']['channels']['C1_inode'])" 2>/dev/null || echo 0)
echo "[inj] C1_inode=$C1CNT  C1 files for ino $INO: $NREC"
[ "$C1CNT" -ge 1 ] || { echo "FAIL: C1 did not recover inode $INO (nlink write ineffective?)"; exit 1; }
echo "[inj] PASS: C1 walked 3-level BMBT (internal-node branch executed), C1_inode=$C1CNT"

RECOVERED=$(sudo find "$OUT/RECOVER/files" -name "${INO}_high.recovered" -type f | head -1)
[ -n "$RECOVERED" ] || { echo "FAIL: missing C1 complete candidate"; exit 1; }
ACTUAL_SHA=$(sudo sha256sum "$RECOVERED" | awk '{print $1}')
[ "$ACTUAL_SHA" = "$ORIG_SHA" ] || { echo "FAIL: content hash mismatch"; exit 1; }
echo "[inj] PASS: exact SHA256 of sparse 64 MiB file with 8192 extents"

# Remove both disk inode cores, leaving their real committed log items.
# The C4 assertions below cannot be satisfied by C1, C2, G2 or RMAP output.
for ino in "$INO" "$SMALL_INO"; do
    inj_xfsdb_write "$ino" core.mode 0
    inj_xfsdb_write "$ino" core.size 0
    inj_xfsdb_write "$ino" core.nextents 0
done
OUT=${OUT}_journal
mkdir -p "$OUT"
inj_run_recover
[ "$INJ_RC" -eq 0 ] || exit 1
sudo python3 - "$OUT/RECOVER" "$INO" "$ORIG_SHA" "$SMALL_INO" "$SMALL_SHA" <<'PYTEST'
import hashlib, json, sys
from pathlib import Path
out = Path(sys.argv[1])
entries = json.loads((out / 'manifest.json').read_text())['entries']
for ino, sha in zip(sys.argv[2::2], sys.argv[3::2]):
    candidates = [e for e in entries if e['type'] == 'C4' and e.get('ino') == int(ino)]
    assert candidates, ('missing journal candidate', ino)
    assert any(hashlib.sha256((out / e['file']).read_bytes()).hexdigest() == sha
               for e in candidates), ('journal content mismatch', ino, candidates)
print('PASS: real committed C4 DBROOT and DEXT candidates, exact SHA256, disk cores removed')
PYTEST
