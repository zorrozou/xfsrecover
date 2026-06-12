#!/bin/bash
# M9.0 — RMAP→BMBT 重建 (G1) 端到端验证
#
# 1) 写文件 + fsync 让 RMAP 落盘 (RMAP 由 mkfs 内置 fsblock-tracking 一直有)
# 2) 用 dd 直接抹掉文件的 inode 块（让 inode core 完全消失）
# 3) 跑 xfsrecover -J -N (skip journal 防止 M5 路径接管)
# 4) 验证 RMAP→BMBT 路径产出 sha256 一致的文件

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M9.0_rmap-rebuild"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m90"
mkdir -p "$TGT"

# 写一个 4MB 文件
dd if=/dev/urandom of="$TGT/victim.bin" bs=1M count=4 status=none conv=fsync
sync
INO=$(stat -c %i "$TGT/victim.bin")
ORIG_MD5=$(md5sum "$TGT/victim.bin" | awk '{print $1}')
ORIG_SIZE=$(stat -c %s "$TGT/victim.bin")
log "victim.bin ino=$INO size=$ORIG_SIZE md5=$ORIG_MD5"

# 让 inode + RMAP 都落盘
sudo xfs_freeze -f "$TARGET_MNT"
sudo xfs_freeze -u "$TARGET_MNT"

# 用 xfs_db 找出 inode 132 在盘上的字节位置
INODE_BYTE=$(sudo xfs_db -r "$DEV_TINY" -c "inode $INO" -c "addr" 2>&1 | grep -oE "byte offset [0-9]+" | head -1 | awk '{print $3}')
log "inode $INO at disk byte offset $INODE_BYTE"

xfs_detach

# 直接 dd 抹掉这 512 字节
log "wiping inode $INO on disk (zero 512 bytes at offset $INODE_BYTE)..."
sudo dd if=/dev/zero of="$DEV_TINY" bs=512 count=1 \
    seek=$((INODE_BYTE / 512)) conv=notrunc 2>&1 | tail -2

# 再次确认 inode 已经损坏（mode/format 应该是 0）
sudo xfs_db -r "$DEV_TINY" -c "inode $INO" -c "p core" 2>/dev/null \
    | grep -E "magic|mode|format|size|nextents" | head -10 | tee -a "$CASE_LOG" || true

# 跑 xfsrecover -J -N (skip journal 让 M9 G1 单独发挥) 不开 -s
log "running xfsrecover -q -J -N -r ..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -J -N -r "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1
rc=$?
[ "$rc" -eq 0 ] || { log "FAIL: rc=$rc"; case_done 1; exit 1; }

# 看 G1 输出
log "G1 log:"
grep -E "G1:|Pass 6" "$CASE_LOG.recover" | head -10 | tee -a "$CASE_LOG"

# 在 RECOVER/files/ 中找 ino=132_*
log "searching for sha256 match (any file in RECOVER/files/)..."
match=0
for f in $(sudo find "$CASE_OUT/RECOVER/files" -type f 2>/dev/null); do
    rsize=$(sudo stat -c %s "$f" 2>/dev/null || echo 0)
    if [ "$rsize" -ge "$ORIG_SIZE" ]; then
        rmd5=$(sudo head -c "$ORIG_SIZE" "$f" | md5sum | awk '{print $1}')
        if [ "$rmd5" = "$ORIG_MD5" ]; then
            log "  MATCH: $f"
            match=1
            break
        fi
    fi
done

if [ "$match" -eq 1 ]; then
    log "PASS: G1 RMAP→BMBT recovered file with sha256 match"
    case_done 0
else
    log "FAIL: no recovered file matches original md5"
    log "  (G1 path may not have triggered, or RMAP segments insufficient)"
    case_done 1
    exit 1
fi
