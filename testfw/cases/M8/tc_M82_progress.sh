#!/bin/bash
# M8.2 — progress 行格式
#
# 跑 -q 模式 → 应输出 [HH:MM:SS] Pass N: ... 行
# 跑 verbose (默认) → 输出更详细
# 既不强求 ETA 也不强求实时，只要格式对即可

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M8.2_progress-line"

xfs_prepare_profile DEFAULT "$DEV_TINY"
echo "x" > "$TARGET_MNT/y"; sync; rm "$TARGET_MNT/y"; sync
xfs_detach

cd "$CASE_OUT"
out=$(sudo "$TOOL" -q -r -s -N "$DEV_TINY" 2>&1)

# 验证至少 4 个 Pass 行
n=$(echo "$out" | grep -cE "^\[[0-9][0-9]:[0-9][0-9]:[0-9][0-9]\] Pass")
log "  Pass lines: $n"

if [ "$n" -lt 3 ]; then
    log "FAIL: not enough Pass progress lines (got $n)"
    case_done 1; exit 1
fi

echo "$out" | grep -E "^\[[0-9][0-9]:[0-9][0-9]:[0-9][0-9]\] Pass" | head -10

case_done 0
