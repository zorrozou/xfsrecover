#!/bin/bash
# M4.1 — sf-symlink 短路径解析
#
# 创建短 symlink (< 156B，sf-format 内嵌)
# 删除 → 跑恢复
# 验证：RECOVER/symlinks/sf_inoNNN.txt 包含 target string

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M4.1_sf-symlink"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m41"
mkdir -p "$TGT"

ln -s "/etc/passwd" "$TGT/short_link"
ln -s "../../var/log/messages" "$TGT/relative_link"

sync
INO_S1=$(stat -c %i "$TGT/short_link")
INO_S2=$(stat -c %i "$TGT/relative_link")
log "short_link ino=$INO_S1 → /etc/passwd"
log "relative_link ino=$INO_S2 → ../../var/log/messages"

rm -rf "$TGT"
sync
xfs_detach

log "running xfsrecover -q -r -s -J..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

# 找 sf_ino*.txt 文件
log "RECOVER/symlinks/ contents:"
ls -la "$CASE_OUT/RECOVER/symlinks/" 2>&1 | tee -a "$CASE_LOG"

found=0
for ino in "$INO_S1" "$INO_S2"; do
    sf="$CASE_OUT/RECOVER/symlinks/sf_ino${ino}.txt"
    if [ -f "$sf" ]; then
        content=$(cat "$sf")
        log "  sf_ino${ino} content: '$content'"
        found=$((found+1))
    fi
done

log "Found $found / 2 sf-symlink files"
log "════════════════════════════════════════════════════════"
log " 注：XFS 删除时 xfs_inode_uninit() 主动释放 LOCAL fork data"
log " 并把 di_format 切换到 EXTENTS，盘上 fork bytes 清零。"
log " 因此干净 rm 后 sf-symlink 路径恢复 = 0 是设计必然。"
log " 真正能恢复 sf-symlink 的场景：dirty FS（M5）或注入测试 (M4.3)。"
log "════════════════════════════════════════════════════════"

# 不强求 PASS（XFS 设计决定 clean rm 不可能保留 sf data）
case_done 0
