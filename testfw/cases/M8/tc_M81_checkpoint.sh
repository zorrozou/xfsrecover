#!/bin/bash
# M8.1 — checkpoint 续跑
#
# 1) mkfs + 创建少量内容
# 2) 在 PASS 1 完成后通过 -N 跑全部，然后手工写一个 .checkpoint
#    模拟 "Pass 1+2+3 已跑过" 的状态
# 3) 第二次跑（不带 -N），看 stderr 是否输出 "skipped (checkpoint)"
# 4) 完成后 .checkpoint 应被清

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M8.1_checkpoint-resume"

xfs_prepare_profile DEFAULT "$DEV_TINY"
echo "dummy" > "$TARGET_MNT/d.txt"; sync; rm "$TARGET_MNT/d.txt"; sync
xfs_detach

OUT="$CASE_OUT/RECOVER"
mkdir -p "$OUT"
# passes_done = bit1 + bit2 + bit3 = 14 (Pass 1, 2, 3 done)
echo '{"version":1,"device":"'$DEV_TINY'","passes_done":14,"start_time":1000,"timestamp":2000}' \
    > "$OUT/.checkpoint"

cd "$CASE_OUT"
out=$(sudo "$TOOL" -q -r -s "$DEV_TINY" 2>&1)
echo "$out" > "$CASE_LOG.run"

if ! echo "$out" | grep -q "restarting scan to rebuild recovery state"; then
    log "FAIL: incomplete legacy checkpoint must trigger full state rebuild"
    case_done 1; exit 1
fi
if echo "$out" | grep -q "skipped (checkpoint)"; then
    log "FAIL: legacy checkpoint skipped unpersisted recovery state"
    case_done 1; exit 1
fi

if [ -f "$OUT/.checkpoint" ]; then
    log "FAIL: .checkpoint not cleaned after success"
    case_done 1; exit 1
fi
log "  .checkpoint cleaned after success ✓"

# Test -N: should not write .checkpoint
sudo rm -f "$OUT/.checkpoint"
sudo "$TOOL" -q -r -s -N "$DEV_TINY" >/dev/null 2>&1
if [ -f "$OUT/.checkpoint" ]; then
    log "FAIL: -N still wrote .checkpoint"
    case_done 1; exit 1
fi
log "  -N suppresses checkpoint ✓"

# Mismatched device in checkpoint should be ignored
echo '{"version":1,"device":"/dev/non-existent","passes_done":14,"start_time":1000,"timestamp":2000}' \
    > "$OUT/.checkpoint"
out=$(sudo "$TOOL" -q -r -s "$DEV_TINY" 2>&1)
if echo "$out" | grep -q "device mismatch"; then
    log "  device mismatch detected → ignored stale .checkpoint ✓"
else
    log "FAIL: stale checkpoint device not detected"
    case_done 1; exit 1
fi

case_done 0
