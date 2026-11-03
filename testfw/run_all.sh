#!/bin/bash
# ─────────────────────────────────────────────────────────────────
# 统一回归驱动器
#
# 用法:
#   bash run_all.sh                  # 跑所有里程碑
#   bash run_all.sh M1 M2            # 只跑 M1 和 M2
#   bash run_all.sh --only smoke     # 只跑标记 smoke 的
#   bash run_all.sh --milestone M1   # 等价于 M1
#
# 用例约定：
#   <TESTFW>/cases/<Mn>/tc_<id>.sh
#   每个用例独立 self-contained，exit 0 == PASS
#
# 环境变量（全可选，默认值匹配生产测试服 ubuntu@101.33.207.161）：
#   TESTFW       — testfw 根目录（默认从脚本路径推断）
#   WORK         — 工作目录（默认 /mnt/work）
#   LOG_DIR      — 日志输出目录（默认 $WORK/logs）
#   TOOL         — xfsrecover 二进制路径
#                  默认 $WORK/xfs_recover/build/db/xfsrecover
#   DEV_TINY..TB — 5 个 tier 设备（默认 /dev/vdb1..5）
#   ALLOWED_DEVS — 设备白名单（默认上述 5 个）
#   TARGET_MNT   — 测试 FS 的 mount point（默认 /mnt/target）
# ─────────────────────────────────────────────────────────────────
set -u
TESTFW=${TESTFW:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)}
WORK=${WORK:-/mnt/work}
# Injection cases keep their scratch images/outputs under XFSR_BASE.
export XFSR_BASE=${XFSR_BASE:-$WORK}
LOG_DIR=${LOG_DIR:-$WORK/logs}
mkdir -p "$LOG_DIR"

. "$TESTFW/lib/common.sh"

MILESTONES=()
ONLY_TAG=""
while [ $# -gt 0 ]; do
    case "$1" in
        --milestone) MILESTONES+=("$2"); shift 2 ;;
        --only) ONLY_TAG="$2"; shift 2 ;;
        [MF][0-9]*) MILESTONES+=("$1"); shift ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done
if [ "${#MILESTONES[@]}" -eq 0 ]; then
    MILESTONES=(M0 M1 M2 M3 M4 M5 M6 M7 M8 M9 M11)
fi

REPORT="$LOG_DIR/run_all_$(date +%Y%m%d_%H%M%S).log"
SUMMARY="$LOG_DIR/run_all_summary_$(date +%Y%m%d_%H%M%S).md"
{
    echo "# run_all  $(date '+%F %T')"
    echo
    echo "milestones: ${MILESTONES[*]}"
    echo "host: $(hostname)  kernel: $(uname -r)"
    echo
    echo "| Case | Result | Elapsed | Log |"
    echo "|------|--------|--------:|-----|"
} > "$SUMMARY"

PASS=0; FAIL=0; SKIP=0
for m in "${MILESTONES[@]}"; do
    dir="$TESTFW/cases/$m"
    [ -d "$dir" ] || { echo "[$m] no cases dir, skip" | tee -a "$REPORT"; continue; }
    for tc in "$dir"/tc_*.sh; do
        [ -f "$tc" ] || continue
        id=$(basename "$tc" .sh)
        # tag filter
        if [ -n "$ONLY_TAG" ]; then
            grep -q "^# *TAG: *.*\\b${ONLY_TAG}\\b" "$tc" || { SKIP=$((SKIP+1)); continue; }
        fi
        log_file="$LOG_DIR/${m}_${id}_$(date +%Y%m%d_%H%M%S).log"
        echo "═══ $m / $id ═══" | tee -a "$REPORT"
        ts0=$(date +%s)
        rc=0; bash "$tc" >"$log_file" 2>&1 || rc=$?
        if [ "$rc" -eq 0 ]; then
            PASS=$((PASS+1)); res=PASS
        elif [ "$rc" -eq 77 ]; then
            SKIP=$((SKIP+1)); res=SKIP     # environment cannot run this case
        else
            FAIL=$((FAIL+1)); res=FAIL
        fi
        ts1=$(date +%s)
        elapsed=$((ts1 - ts0))
        printf "| %s/%s | %s | %ds | \`%s\` |\n" "$m" "$id" "$res" "$elapsed" "$(basename "$log_file")" >> "$SUMMARY"
        echo "  → $res  rc=$rc  ${elapsed}s  $log_file" | tee -a "$REPORT"
    done
done

{
    echo
    echo "## Result"
    echo "- PASS: $PASS"
    echo "- FAIL: $FAIL"
    echo "- SKIP: $SKIP"
} | tee -a "$SUMMARY"

echo
echo "Summary: $SUMMARY"
echo "Report:  $REPORT"
[ "$FAIL" -eq 0 ]
