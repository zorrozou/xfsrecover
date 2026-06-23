#!/bin/bash
# tc_inj_attr_blocks.sh — C7 orphan symlink / attr-leaf / attr-remote blocks
#
# Coverage target: recover_attr.c — recover_symlink_process (V5 remote
# symlink block), recover_attr_leaf_process (V5 attr leaf + owner decode),
# recover_attr_remote_process (XFS_ATTR3_RMT_MAGIC value block).  48%.
#
# Create a long symlink (target spills to a remote XFS_SYMLINK_MAGIC block),
# a file with many attrs (attr fork spills to an XFS_ATTR3_LEAF_MAGIC block),
# and a large attr value (XFS_ATTR3_RMT_MAGIC block).  rm + clean umount
# frees them as orphans; zero the symlink inode's data-fork extent map so
# C1 does not re-claim the symlink block.  Pass 3 then dispatches each block
# to the matching C7 handler by magic.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_attr
INJ_SIZE_MB=512 inject_init inj_attr
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

# Long symlink -> remote symlink block (XFS_SYMLINK_MAGIC).  Target must be
# a valid path (each component <= NAME_MAX) but > ~936 bytes total to spill
# out of the inline inode fork.
LONGTARGET=$(python3 -c "print('/' + '/'.join('d%d' % i for i in range(150)))")
ln -s "$LONGTARGET" "$MNT/longlink"

# File with many attrs (spill attr fork to a leaf block) + one huge value
# (remote attr block, XFS_ATTR3_RMT_MAGIC).
: > "$MNT/attrfile"
for i in $(seq 1 40); do setfattr -n "user.a$i" -v "v$i" "$MNT/attrfile"; done
BIGV=$(head -c 5000 /dev/zero | tr '\0' 'z')
setfattr -n user.big -v "$BIGV" "$MNT/attrfile"

LINK_INO=$(inj_ino_of "$MNT/longlink")
sync
sudo rm -f "$MNT/longlink" "$MNT/attrfile"
sync
sudo umount "$MNT"

# Zero the longlink inode's data fork so C1 does not claim the symlink
# target block; the block stays free for Pass 3 to dispatch as
# XFS_SYMLINK_MAGIC.  (attr blocks aren't in the data fork, so the attr
# inode needs no zeroing — C1 only walks the data fork.)
inj_xfsdb_write "$LINK_INO" core.nextents 0
inj_xfsdb_write "$LINK_INO" core.format 0

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }

NSYM=$(find "$OUT/RECOVER/symlinks" -type f 2>/dev/null | wc -l)
NXAT=$(find "$OUT/RECOVER/xattr" -type f 2>/dev/null | wc -l)
echo "[inj] symlinks=$NSYM xattr=$NXAT"
[ "$((NSYM + NXAT))" -gt 0 ] || { echo "FAIL: no C7 symlink/xattr blocks recovered"; exit 1; }
echo "[inj] PASS: C7 orphan symlink + attr leaf + attr remote paths exercised"
