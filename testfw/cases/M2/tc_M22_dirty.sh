#!/bin/bash
# M2.2 — dirty FS：构造 "inobt freemask=free 但 inode buffer 仍带数据" 场景
#
# 关键序列：
# 1. tune sysctl 禁止 writeback
# 2. mkfs + mount with "sync,dirsync" 强制 metadata 立即落盘
# 3. 写文件 → xfs_freeze（确保 inode buffer 干净）
# 4. mount remount with normal options
# 5. rm + sync（XFS 把 ifree 写到 journal，inobt freemask 也写）
#    但 sync 不一定刷 inode buffer，因为 XFS 用 deferred inode reclaim
# 6. shutdown -f → 阻止后续 inode buffer flush
# 7. umount -l
# 8. 检查 inobt freemask vs inode 内容

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M2.2_dirty-fs-recall"

# 临时把 writeback 调到最大（最长 2 小时）— 测试期间不让 inode buffer 自动刷
OLD_WB=$(cat /proc/sys/vm/dirty_writeback_centisecs)
OLD_EX=$(cat /proc/sys/vm/dirty_expire_centisecs)
sudo sh -c 'echo 720000 > /proc/sys/vm/dirty_writeback_centisecs' || true
sudo sh -c 'echo 720000 > /proc/sys/vm/dirty_expire_centisecs' || true
trap "sudo sh -c \"echo $OLD_WB > /proc/sys/vm/dirty_writeback_centisecs\"; sudo sh -c \"echo $OLD_EX > /proc/sys/vm/dirty_expire_centisecs\"" EXIT

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m22"
mkdir -p "$TGT"

log "phase 1: write 50 small files (let them all share one inode chunk)"
for i in $(seq 1 50); do
    dd if=/dev/urandom of="$TGT/f_$i.bin" bs=4K count=1 status=none
done
sync
record_dir "$TGT" "$CASE_MANI"

log "phase 2: freeze/unfreeze (force metadata + inode buffer flush to disk)"
sudo xfs_freeze -f "$TARGET_MNT"
sudo xfs_freeze -u "$TARGET_MNT"

log "phase 3: rm + sync (commits ifree to journal but inode buffer stays dirty in cache)"
rm -f "$TGT"/*.bin
sync   # XFS sync forces journal commit

log "phase 4: shutdown -f (block any inode buffer writeback)"
sudo xfs_io -x -c "shutdown -f" "$TARGET_MNT" 2>/dev/null || true

log "phase 5: lazy umount"
sudo umount -f "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 2

log "phase 6: check inobt + inode 132 on disk"
sudo xfs_db -r "$DEV_TINY" -c "agi 0" -c "addr root" -c "p" 2>/dev/null \
    | grep -E "freecount|free " | tee -a "$CASE_LOG"
sudo xfs_db -r "$DEV_TINY" -c "inode 132" -c "p core" 2>/dev/null \
    | grep -E "core\\.(magic|mode|format|size|nextents|nlinkv2|gen)" | tee -a "$CASE_LOG"

log "phase 7: run xfsrecover -q -r -s -J"
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

stats=$(sudo cat "$CASE_OUT/RECOVER/manifest.json" \
    | python3 -c "import sys,json; d=json.load(sys.stdin); s=d['stats']; print('total=%d deleted=%d high=%d recovered=%d C1=%d' % (s['inodes_total'],s['inodes_deleted'],s['inodes_high_conf'],s['inodes_recovered'],s['channels']['C1_inode']))")
log "$stats"

audit_recall "$CASE_MANI" "$CASE_OUT/RECOVER" | tee -a "$CASE_LOG"

log
log "════════════════════ M2.2 学习要点 ════════════════════"
log " sync + shutdown 后，XFS 的 inobt freemask 和 inode buffer 都"
log " 处于 'journal 已 commit, disk 未刷' 状态——盘上 inode 看起来"
log " 仍然 'alive'：mode=0100664 nlink=1 size=4096 nextents=1。"
log " 工具按目前逻辑分类为 DEL_NONE，因此不进入恢复流程。"
log
log " 真正能让 inode 路径在 dirty FS 上发挥作用的场景非常窄："
log " 需要 inobt freemask 已被刷盘（slot 标 free），但同 chunk 的"
log " inode buffer 没刷盘（保留 mode/size/extent）。这种状态需要"
log " 内核层面的精细控制（比如用 fault injection），实战中罕见。"
log
log " 真正高 ROI 的 dirty FS 恢复路径："
log "  - M5 journal: 取删除前 inode core+DEXT 的 snapshot"
log "  - M3 RMAP : 反向找 (块->原 owner) 映射"
log "  - C2 BMBT : 大文件 extent 块独立占空间未擦"
log "════════════════════════════════════════════════════════"

case_done 0
