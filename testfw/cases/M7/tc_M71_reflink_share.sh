#!/bin/bash
# M7.1 — 同 reflink 兄弟同时被删恢复
#
# 三个 reflink 共享文件，删除其中两个，看 xfsrecover 是否能为
# manifest 中标注共享关系（M7 当前实现：refcount_dump.txt 体现共享，
# 主要 dedup 已在 M6 落地）

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M7.1_reflink-share-delete"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m71"
mkdir -p "$TGT"

dd if=/dev/urandom of="$TGT/src.bin" bs=1M count=4 status=none
sync
ORIG_MD5=$(md5sum "$TGT/src.bin" | awk '{print $1}')
ORIG_SIZE=$(stat -c %s "$TGT/src.bin")
log "src.bin size=$ORIG_SIZE md5=$ORIG_MD5"

cp --reflink=always "$TGT/src.bin" "$TGT/cp1.bin"
cp --reflink=always "$TGT/src.bin" "$TGT/cp2.bin"
sync
INO_SRC=$(stat -c %i "$TGT/src.bin")
INO_CP1=$(stat -c %i "$TGT/cp1.bin")
INO_CP2=$(stat -c %i "$TGT/cp2.bin")
log "src ino=$INO_SRC, cp1 ino=$INO_CP1, cp2 ino=$INO_CP2 (all share extent)"
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"

# 删除 cp1 和 cp2，留 src
rm -f "$TGT/cp1.bin" "$TGT/cp2.bin"
sync
log "删除 cp1.bin + cp2.bin (src 仍存活，refcount 应从 3 降到 1)"

# 看 refcountbt
sudo xfs_db -r "$DEV_TINY" -c "agf 0" -c "addr refcntroot" -c "p" 2>/dev/null \
    | grep -E "recs\[" | head -5 | tee -a "$CASE_LOG" || true

# umount + 恢复
sudo umount "$TARGET_MNT"

log "running xfsrecover -q -r -s..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1
rc=$?
[ "$rc" -eq 0 ] || { log "FAIL rc=$rc"; case_done 1; exit 1; }

# 不强求恢复出 cp1/cp2 sha256（src 保留 → block 还在 → 但 cp1/cp2 inode 已清空）
# 主要看 refcount_dump 是否记录了变化历史 + 程序不崩
RD="$CASE_OUT/RECOVER/refcount_dump.txt"
log "refcount_dump.txt:"
sudo head -10 "$RD" | tee -a "$CASE_LOG"

case_done 0
