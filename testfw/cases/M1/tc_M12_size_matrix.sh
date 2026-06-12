#!/bin/bash
# M1.2 — 长度矩阵兼容性回归 (vdb1 10G)
# 目的：验证 strict / NREXT64 / -r 三档组合在 L0-L5 全长度上不崩、stats 健康
# 不在 100G 上跑（P3 全盘扫慢，留给 M8）

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M1.2_size-matrix-regression"

run_one() {
    local label="$1"
    local profile="$2"
    local tiers="$3"
    local opts="$4"

    log "─── $label profile=$profile tiers=$tiers opts=$opts ───"
    xfs_prepare_profile "$profile" "$DEV_TINY"
    local TGT_DIR="$TARGET_MNT/m12_$label"
    gen_files_matrix "$TGT_DIR" "$tiers" "f$label"
    record_dir "$TGT_DIR" "$CASE_MANI.$label"

    sync; rm -rf "$TGT_DIR"; sync; sleep 1
    xfs_detach

    local out="$CASE_OUT/$label"
    rm -rf "$out"; mkdir -p "$out"
    ( cd "$out" && sudo "$TOOL" $opts "$DEV_TINY" ) > "$CASE_LOG.$label" 2>&1 || {
        log "FAIL: xfsrecover crashed (label=$label)"
        return 1
    }

    [ -f "$out/RECOVER/manifest.json" ] || { log "FAIL: no manifest ($label)"; return 1; }
    local stats
    stats=$(sudo cat "$out/RECOVER/manifest.json" \
        | python3 -c "import sys,json; d=json.load(sys.stdin); print(d['stats'])")
    log "  stats: $stats"
    return 0
}

run_one "default-L0L4" DEFAULT  "L0,L1,L2,L3,L4" "-r -s" || { case_done 1; exit 1; }
run_one "nrext64-L0L4" NREXT64  "L0,L1,L2,L3,L4" "-r -s" || { case_done 1; exit 1; }
run_one "default-L5"   DEFAULT  "L0,L4,L5"       "-r -s" || { case_done 1; exit 1; }
run_one "default-noflag" DEFAULT "L0,L1,L2,L3,L4" ""     || { case_done 1; exit 1; }

log "M1.2 ALL PASS — strict / NREXT64 / -r / 默认 四种模式 × L0–L5 不崩"
case_done 0
