#!/bin/bash
# ─────────────────────────────────────────────────────────────────
# M0.1 — 真盘端到端烟雾测试（vdb1 10G）
#
# 目标：验证完整链路 — mkfs profile → 写文件 → 记录 manifest → 删 → umount
#       → 调现有 xfsrecover → audit_recall → 输出 markdown 表
#
# 这是 M1 之前的"已知现状基线"，记录 M0 时刻的现有恢复率。
# ─────────────────────────────────────────────────────────────────
set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M0.1_baseline_vdb1"

# 1. 准备 vdb1，DEFAULT profile
xfs_prepare_profile DEFAULT "$DEV_TINY"

# 2. 写入 L0–L4 长度矩阵
TGT_DIR="$TARGET_MNT/m0_baseline"
gen_files_matrix "$TGT_DIR" L0,L1,L2,L3,L4 base
record_dir "$TGT_DIR" "$CASE_MANI"

# 3. sync + 删 + 强制元数据落盘
sync
sudo xfs_freeze -f "$TARGET_MNT" 2>/dev/null || true
sudo xfs_freeze -u "$TARGET_MNT" 2>/dev/null || true
rm -rf "$TGT_DIR"
sync
sleep 1

# 4. 卸载 + 跑恢复
xfs_detach
log "running xfsrecover on $DEV_TINY..."
( cd "$CASE_OUT" && sudo "$TOOL" "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true
log "recover done; output at $CASE_OUT"

# 5. audit_recall
audit_recall "$CASE_MANI" "$CASE_OUT/RECOVER" | tee -a "$CASE_LOG"

# baseline 不强制 PASS，只记录现状
case_done 0
