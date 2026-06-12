#!/bin/bash
# M2.3 — 长度分层召回率统计（兼容性 + 数据可视化用例）
# 干净 rm 场景下，详细记录各 tier 召回情况，建立 M2 时刻基线。

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M2.3_size-tier-recall"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m23"
gen_files_matrix "$TGT" L0,L1,L2,L3,L4,L5 t23
record_dir "$TGT" "$CASE_MANI"

sync; rm -rf "$TGT"; sync; sleep 1
xfs_detach

log "running xfsrecover -q -r -s..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

audit_recall "$CASE_MANI" "$CASE_OUT/RECOVER" | tee -a "$CASE_LOG"

# 这是 baseline 用例；不强求高召回（M3/M5 才能改善）
case_done 0
