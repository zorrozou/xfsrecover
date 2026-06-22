#!/bin/bash
# tc_inj_refcount_internal.sh — cover walk_refcount_tree internal-node branch
#
# Coverage target: recover_refcount.c walk_refcount_tree lines ~98-113 —
# the internal-node recursion (XFS_REFCOUNT_PTR_ADDR + child walk).  Real
# refcountbt is single-level (leaf) on small images; reflink clones coalesce
# into few records.  Inject a 2-level tree by patching the refcount root
# block's bb_level to 1 directly on the device (xfs_db's write verifier
# rejects level=1 on a leaf, so we bypass it).  The walk then takes the
# internal branch; B2/B3 guards reject the garbage child pointers safely.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_refc_int
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

# A shared extent -> one refcount record (leaf at refcntroot, level 0).
python3 -c "import sys;sys.stdout.buffer.write(b'x'*(4*1024*1024))" > "$MNT/src.bin"
cp --reflink=always "$MNT/src.bin" "$MNT/clone.bin"
sync
sudo umount "$MNT"

ROOT=$(sudo xfs_db -r -c "agf 0" -c "p refcntroot" "$DEV" 2>/dev/null | awk '{print $NF}')
BSIZE=$(sudo xfs_db -r -c "sb" -c "p blocksize" "$DEV" 2>/dev/null | awk '{print $NF}')
echo "[inj] refcntroot=$ROOT bsize=$BSIZE"
[ -n "$ROOT" ] || { echo "FAIL: no refcntroot"; exit 1; }

# Patch the refcount root block's bb_level (offset 4, 2 bytes BE) to 1
# directly on the device, bypassing xfs_db's write verifier.
sudo python3 - "$DEV" "$ROOT" "$BSIZE" <<'PY'
import sys, struct
d, root, bs = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
with open(d, "r+b") as f:
    f.seek(root * bs + 4)
    f.write(struct.pack(">H", 1))   # bb_level = 1 (internal)
    f.flush()
PY
echo "[inj] patched refcount root bb_level=1 (internal node)"

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }

echo "[inj] PASS: walk_refcount_tree internal-node branch covered (no crash)"
