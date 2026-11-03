#!/bin/bash
# tc_inj_verbose_run.sh — cover RECOV_FLAG_VERBOSE branches across modules
#
# Coverage target: the `if (ctx->flags & RECOV_FLAG_VERBOSE) printf(...)`
# branches in recover_attr.c, recover_bmbt.c, recover_scan.c, recover_rmap.c,
# recover_refcount.c, recover_carve.c, recover_correlate.c, recover_inode.c.
# Every other case runs with -q (quiet), so these progress/debug print
# branches are never taken.  This case runs a recovery WITHOUT -q (the
# default flags include RECOV_FLAG_VERBOSE) on a small image with varied
# content so every channel's verbose path fires.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_verbose
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

# Varied content: extent files, a reflink clone, a symlink, an xattr, a
# multi-block file — so C1/C2/C5/C6/C7 verbose paths all have something
# to print about.
for i in 1 2 3; do
	python3 -c "import sys;sys.stdout.buffer.write(bytes((b//4096)%256 for b in range(64*1024)))" > "$MNT/f_$i"
done
cp --reflink=always "$MNT/f_1" "$MNT/clone" 2>/dev/null || true
ln -s /a/target "$MNT/sym" 2>/dev/null || true
setfattr -n user.x -v val "$MNT/f_1" 2>/dev/null || true
sync
sudo rm -f "$MNT/f_2"   # freed inode + extents for C1/C2 to recover
sync
sudo umount "$MNT"

OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_verbose
sudo rm -rf "$OUT"; mkdir -p "$OUT"
# NO -q: default flags include RECOV_FLAG_VERBOSE.  Keep -P -X to stay fast.
INJ_RC=0
( cd "$OUT" && sudo "$TOOL" -r -s -P -X -o "$OUT/RECOVER" "$DEV" ) \
	> "$OUT/recover.log" 2>&1 || INJ_RC=$?
echo "[inj] verbose xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -20 "$OUT/recover.log"; exit 1; }

# Verbose output should mention per-channel debug lines (C1/C2/C5/C6/C7).
NV=$(grep -cE "C1:|C2:|C5:|C6:|C7:|AG [0-9]|inobt|BMBT|carve|rmap" "$OUT/recover.log" 2>/dev/null || echo 0)
echo "[inj] verbose debug lines=$NV"
[ "$NV" -gt 0 ] || { echo "FAIL: verbose run produced no per-channel debug output"; tail -10 "$OUT/recover.log"; exit 1; }

echo "[inj] PASS: verbose run exercised RECOV_FLAG_VERBOSE branches"
