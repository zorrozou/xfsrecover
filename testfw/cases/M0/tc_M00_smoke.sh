#!/bin/bash
# ─────────────────────────────────────────────────────────────────
# M0 — 烟雾自检：lib/common.sh 加载 + size_set + gen_files 全过
# 不动盘，纯本地，run_all 第一关
# ─────────────────────────────────────────────────────────────────
set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M0.0_smoke"

# 1. mkfs profile 字符串
for p in DEFAULT PARENT NREXT64 SPARSE FULL NORMS; do
    out=$(mkfs_profile "$p")
    [ -n "$out" ] || { log "profile $p empty"; exit 1; }
    log "profile $p: $out"
done

# 2. size_set
log "L0: $(size_set_L0)"
log "L1: $(size_set_L1)"
log "L2: $(size_set_L2)"
log "L3: $(size_set_L3)"

# 3. gen_files_matrix in tmp
TMP=$(mktemp -d)
gen_files_matrix "$TMP" L0,L1,L2 smoke
n=$(find "$TMP" -type f | wc -l)
# L0:1 + L1:4 + L2:2 = 7
expected=7
log "generated $n files (expected $expected)"
[ "$n" -eq "$expected" ] || { log "FAIL: count mismatch"; exit 1; }

# 4. record_dir
record_dir "$TMP" /tmp/smoke.mani
lines=$(wc -l < /tmp/smoke.mani)
log "manifest lines: $lines"
[ "$lines" -eq "$n" ] || { log "manifest line count mismatch"; exit 1; }

# 5. precise size check
for f in "$TMP"/*; do
    sz=$(stat -c %s "$f")
    name=$(basename "$f")
    expect=$(echo "$name" | sed -nE 's/.*_L[0-9]+_([0-9]+)\.bin/\1/p')
    if [ -n "$expect" ] && [ "$sz" != "$expect" ]; then
        log "FAIL: $name size $sz != expected $expect"; exit 1
    fi
done
log "all file sizes match expected"

rm -rf "$TMP" /tmp/smoke.mani
case_done 0
