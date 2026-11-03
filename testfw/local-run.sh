#!/bin/bash
# ─────────────────────────────────────────────────────────────────
# testfw/local-run.sh — 本机回归（无需生产测试服）
#
# 用法:
#   bash testfw/local-run.sh                  # 跑默认子集 (M0)
#   bash testfw/local-run.sh M0 M5            # 指定 milestone
#   SIZE_MB=512 bash testfw/local-run.sh M0 M1   # 自定义 loopback 大小
#
# 工作流:
#   1. 在 /tmp 下创建若干 sparse 文件作为 DEV_TINY/MID/...
#   2. losetup 关联到 /dev/loopN
#   3. 设置 DEV_* / TARGET_MNT / WORK / TOOL 环境变量
#   4. 调用现有 testfw/run_all.sh
#   5. 退出时自动清理 loop / mount / tmp 目录
#
# 限制:
#   - 不适合需要 100GB+ 大盘的 case (M11/Mall 的 vdb3 测试)
#     默认只设 DEV_TINY (256MB)，其他 DEV 缺失就让用例自然 SKIP
#   - 需要 sudo 权限（mkfs / mount / losetup / xfs_db）
#
# 平台:
#   仅 Linux（loopback + XFS 内核支持）。macOS / WSL1 不支持。
# ─────────────────────────────────────────────────────────────────
set -eu

# ── parameters ───────────────────────────────────────────────────
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)

SIZE_MB=${SIZE_MB:-512}                                    # default DEV_TINY size
MILESTONES=("${@:-M0}")                                         # default to M0 only
WORK_LOCAL=${WORK_LOCAL:-$(mktemp -d /tmp/xfsrecover-local.XXXXXX)}            # local working area
TARGET_MNT=${TARGET_MNT:-$WORK_LOCAL/target}                # mount point

# Build dir for the meson binary
BUILD_DIR=${BUILD_DIR:-$REPO_ROOT/build}

# ── pre-flight checks ────────────────────────────────────────────
if [[ "$(uname -s)" != "Linux" ]]; then
    echo "FATAL: local-run.sh requires Linux (loopback + XFS)" >&2
    exit 1
fi
for cmd in losetup mkfs.xfs mount sudo; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "FATAL: missing command: $cmd" >&2; exit 1
    fi
done
if [[ ! -x "$BUILD_DIR/db/xfsrecover" ]]; then
    echo "FATAL: xfsrecover binary not found at $BUILD_DIR/db/xfsrecover" >&2
    echo "       run: meson setup $BUILD_DIR && meson compile -C $BUILD_DIR" >&2
    exit 1
fi

# ── cleanup hooks ────────────────────────────────────────────────
LOOPS_TO_DETACH=()
cleanup() {
    set +e
    sudo umount "$TARGET_MNT" 2>/dev/null || true
    for ldev in "${LOOPS_TO_DETACH[@]}"; do
        sudo losetup -d "$ldev" 2>/dev/null || true
    done
    rm -rf "$WORK_LOCAL"/img-*.bin 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# ── prepare workspace ────────────────────────────────────────────
mkdir -p "$WORK_LOCAL" "$TARGET_MNT"
sudo chown "$USER:$USER" "$TARGET_MNT" 2>/dev/null || true

echo "[$(date +%H:%M:%S)] local-run.sh"
echo "  REPO_ROOT  = $REPO_ROOT"
echo "  WORK_LOCAL = $WORK_LOCAL"
echo "  TARGET_MNT = $TARGET_MNT"
echo "  TOOL       = $BUILD_DIR/db/xfsrecover"
echo "  SIZE_MB    = $SIZE_MB"
echo "  MILESTONES = ${MILESTONES[*]}"

# ── allocate loopback devices ───────────────────────────────────
# DEV_TINY (default) is mandatory; others are optional.  When user asks
# for big-disk milestones we'd need DEV_BIG (500GB) which is not
# practical on a laptop — those cases will fail / skip naturally.
allocate_loop() {
    local img_path="$1" size_mb="$2"
    : > "$img_path"
    truncate -s "${size_mb}M" "$img_path"
    local dev
    dev=$(sudo losetup --find --show "$img_path")
    LOOPS_TO_DETACH+=("$dev")
    sudo blockdev --setrw "$dev"
    echo "  loop: $img_path ($size_mb MB) -> $dev" >&2
    DEV_TINY="$dev"
}

allocate_loop "$WORK_LOCAL/img-tiny.bin" "$SIZE_MB"
DEV_MID="$DEV_TINY"   # alias to TINY for now (no separate large loop)
DEV_BIG="$DEV_TINY"
DEV_HUGE="$DEV_TINY"
DEV_TB="$DEV_TINY"

# ── env-var setup for run_all.sh ─────────────────────────────────
export TESTFW_DIR="$SCRIPT_DIR"
export WORK="$WORK_LOCAL"
export LOG_DIR="$WORK_LOCAL/logs"
export MANIFEST_DIR="$WORK_LOCAL/manifests"
export RECOVER_BASE="$WORK_LOCAL/recover_out"
export TARGET_MNT
export TOOL="$BUILD_DIR/db/xfsrecover"
export TOOL_FI=${TOOL_FI:-$BUILD_DIR/test/xfsrecover-fi}
export DEV_TINY DEV_MID DEV_BIG DEV_HUGE DEV_TB
# Allowlist must include the loop devices (and stay restrictive otherwise).
export ALLOWED_DEVS="$DEV_TINY $DEV_MID $DEV_BIG $DEV_HUGE $DEV_TB"

mkdir -p "$LOG_DIR" "$MANIFEST_DIR" "$RECOVER_BASE"

# ── run ─────────────────────────────────────────────────────────
echo "[$(date +%H:%M:%S)] launching run_all.sh ${MILESTONES[*]}"
rc=0
bash "$SCRIPT_DIR/run_all.sh" "${MILESTONES[@]}" || rc=$?

echo
echo "[$(date +%H:%M:%S)] local-run.sh done (rc=$rc)"
echo "  logs:      $LOG_DIR"
echo "  manifests: $MANIFEST_DIR"
echo "  recover:   $RECOVER_BASE"
exit $rc
