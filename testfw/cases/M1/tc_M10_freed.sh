#!/bin/bash
# M1.0 — A2/A3-lite/D1 联调：开启 -r (scan freed) 看召回率
# 与 M0.1 用同一文件矩阵，区别只是用 -r 跑 xfsrecover

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M1.0_freed-scan"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT_DIR="$TARGET_MNT/m1_freed"
gen_files_matrix "$TGT_DIR" L0,L1,L2,L3,L4 base
record_dir "$TGT_DIR" "$CASE_MANI"

sync
rm -rf "$TGT_DIR"
sync; sleep 1
xfs_detach

log "running xfsrecover -r (scan freed) on $DEV_TINY..."
( cd "$CASE_OUT" && sudo "$TOOL" -r "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true
log "recover done; output at $CASE_OUT"

audit_recall "$CASE_MANI" "$CASE_OUT/RECOVER" | tee -a "$CASE_LOG"
case_done 0
