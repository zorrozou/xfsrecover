#!/bin/bash
# tc_inj_multilevel_refcount.sh — Pass 4.5 multi-level refcountbt walk
#
# Coverage target: recover_refcount.c walk_refcount_tree internal-node path
# (XFS_REFCOUNT_PTR_ADDR(maxrecs) + the refcount root/child reads [A3]).
#
# Reflink a file many times so many physical blocks have refcount > 1,
# producing > ~250 refcountbt records per AG -> 2-level refcountbt.  Pass 4.5
# walks root(internal) -> leaves.  Assert: no crash + Pass 4.5 ran.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_refc
INJ_SIZE_MB=2048 inject_init inj_refc
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1 -d agcount=2

# 16 MiB source; share every other block once.  Shared blocks (refcount 2)
# alternate with unshared ones, so each needs its own refcount record:
# 2048 records > one leaf (~250) -> multi-level refcountbt.
python3 -c "import sys; sys.stdout.buffer.write(bytes((b//4096)%256 for b in range(16*1024*1024)))" > "$MNT/src.bin"
args=()
for ((b = 1; b < 4096; b += 2)); do args+=( -c "reflink $MNT/src.bin $((b * 4096)) $((b * 4096)) 4096" ); done
xfs_io -f "${args[@]}" "$MNT/clone.bin" >/dev/null
sync
sudo umount "$MNT"

LVL=$(sudo xfs_db -r "$DEV" -c "agf 0" -c "p refcntlevel" 2>/dev/null | awk '{print $NF}')
echo "[inj] AG0 refcountbt level = $LVL (>=2 means multi-level)"
[ "${LVL:-0}" -ge 2 ] || { echo "FAIL: fixture: refcountbt not multi-level (level=$LVL)"; exit 1; }

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }
n=$(sudo grep -c "refcount=2" "$OUT/RECOVER/refcount_dump.txt" || true)
[ "$n" -ge 2048 ] || { echo "FAIL: only $n shared-extent records dumped (want 2048)"; exit 1; }
echo "[inj] PASS: Pass 4.5 walked the multi-level refcountbt ($n records)"
