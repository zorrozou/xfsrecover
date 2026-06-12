#!/bin/bash
# ─────────────────────────────────────────────────────────────────
# M0 测试基础设施 — 公共库 lib/common.sh
#
# 在 lib_xfs_test.sh 之上叠加：
#   - mkfs profile (DEFAULT/PARENT/NREXT64/SPARSE/FULL)
#   - SIZE_MATRIX 标准长度集 + 文件构造器
#   - 统一 case 框架 (case_init / case_done)
#   - 召回率统计
# ─────────────────────────────────────────────────────────────────
# shellcheck disable=SC2034,SC1090
set -u

# 复用现有库
: "${TESTFW_DIR:=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
. "$TESTFW_DIR/lib_xfs_test.sh"

# ─── 设备规划 ──────────────────────────────────────────────────
# 默认指向生产测试服 (vdb1..5)；本机或 CI 可通过环境变量覆盖：
#   DEV_TINY=/dev/loop0 DEV_MID=/dev/loop1 ...  bash run_all.sh
# 5 个 tier 由小到大；用例按需选择（测试只要求小盘的从 DEV_TINY 走，
# 大盘场景的可以 SKIP 或退化到本机能负担的容量）。
DEV_TINY=${DEV_TINY:-/dev/vdb1}    # 10G   单元/注入快速迭代
DEV_MID=${DEV_MID:-/dev/vdb2}      # 100G  端到端长度矩阵主战场
DEV_BIG=${DEV_BIG:-/dev/vdb3}      # 500G  大文件 + 重碎片
DEV_HUGE=${DEV_HUGE:-/dev/vdb4}    # 2T    压力 + 极端损坏
DEV_TB=${DEV_TB:-/dev/vdb5}        # 7.4T  TB 级最终验收

# ─── mkfs profiles ─────────────────────────────────────────────
# 用法： xfs_prepare_profile DEFAULT /dev/vdb1
mkfs_profile() {
    local p="$1"
    case "$p" in
        DEFAULT)
            echo "-m crc=1,reflink=1,rmapbt=1,finobt=1"
            ;;
        PARENT)
            # parent ptr 需要 xfsprogs 6.6+；当前服务器 6.6.0 ✓
            echo "-m crc=1,reflink=1,rmapbt=1,finobt=1 -i parent=1"
            ;;
        NREXT64)
            echo "-m crc=1,reflink=1,rmapbt=1,finobt=1 -i nrext64=1"
            ;;
        SPARSE)
            echo "-m crc=1,reflink=1,rmapbt=1,finobt=1 -i sparse=1"
            ;;
        FULL)
            echo "-m crc=1,reflink=1,rmapbt=1,finobt=1 -i parent=1,nrext64=1,sparse=1"
            ;;
        NORMS) # 老式 no-rmapbt no-reflink，对照用
            echo "-m crc=1,reflink=0,rmapbt=0,finobt=1"
            ;;
        *)  die "unknown mkfs profile: $p" ;;
    esac
}

# 对 xfs_prepare 加一层 profile 包装
xfs_prepare_profile() {
    local profile="$1" dev="$2"
    local opts
    opts=$(mkfs_profile "$profile")
    # xfs_prepare 自身已加了 -m crc=1 -m reflink=0；这里我们要覆盖它
    # 直接调 sudo mkfs.xfs，不复用 xfs_prepare 的 reflink=0 默认
    assert_allowed_dev "$dev"
    for mp in $(mount | grep "$dev" | awk '{print $3}'); do
        sudo umount "$mp" 2>/dev/null || sudo umount -l "$mp" 2>/dev/null || true
    done
    sudo umount "$dev" 2>/dev/null || sudo umount -l "$dev" 2>/dev/null || true
    sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
    sleep 1
    log "mkfs.xfs ($profile) $dev :: $opts"
    # shellcheck disable=SC2086
    sudo mkfs.xfs -f $opts "$dev" >/dev/null || die "mkfs.xfs failed (profile=$profile)"
    sudo mkdir -p "$TARGET_MNT"
    sudo mount -o noatime "$dev" "$TARGET_MNT" || die "mount failed"
    sudo chown ubuntu:ubuntu "$TARGET_MNT"
    log "mounted $dev at $TARGET_MNT (profile=$profile)"
}

# ─── SIZE_MATRIX：标准长度集 ───────────────────────────────────
# 每个 tier 给若干代表性大小，单位 byte
size_set_L0() { echo "0"; }
size_set_L1() { echo "1 64 256 700"; }
size_set_L2() { echo "1024 4096"; }
size_set_L3() { echo "16384 65536 262144"; }
size_set_L4() { echo "1048576 4194304 16777216"; }
size_set_L5() { echo "67108864 268435456"; }
size_set_L6() { echo "1073741824 4294967296"; }                 # 1G/4G —— 需 vdb2+
size_set_L7() { echo "17179869184 68719476736"; }                # 16G/64G —— 需 vdb3+
size_set_L8() { echo "274877906944"; }                            # 256G —— 需 vdb4+

# size_set_for L0,L1,L2 → 拼接（无 IFS 污染）
size_set_for() {
    local tiers="$1"
    local t
    for t in ${tiers//,/ }; do
        case "$t" in
            L0) size_set_L0 ;;
            L1) size_set_L1 ;;
            L2) size_set_L2 ;;
            L3) size_set_L3 ;;
            L4) size_set_L4 ;;
            L5) size_set_L5 ;;
            L6) size_set_L6 ;;
            L7) size_set_L7 ;;
            L8) size_set_L8 ;;
            *) die "unknown size tier: $t" ;;
        esac
    done | tr ' ' '\n' | grep -v '^$'
}

# 写文件：精确大小 + 随机内容（来自 /dev/urandom）+ 立即 sync
# Usage: gen_file <path> <size_bytes>
gen_file() {
    local path="$1" size="$2"
    if [ "$size" = "0" ]; then
        : > "$path"
        return 0
    fi
    # 用 dd 拼出精确大小
    if [ "$size" -le 65536 ]; then
        dd if=/dev/urandom of="$path" bs=1 count="$size" status=none
    else
        local mb=$((size / 1048576))
        local rem=$((size % 1048576))
        if [ "$mb" -gt 0 ]; then
            dd if=/dev/urandom of="$path" bs=1M count="$mb" status=none
        fi
        if [ "$rem" -gt 0 ]; then
            dd if=/dev/urandom of="$path" bs=1 count="$rem" \
               seek="$((mb * 1048576))" status=none conv=notrunc 2>/dev/null \
               || dd if=/dev/urandom bs=1 count="$rem" status=none >> "$path"
        fi
    fi
}

# 按 tier 列表批量生成文件
# Usage: gen_files_matrix <out_dir> <tiers> [name_prefix]
# 文件名：<prefix>_<tier>_<size>.bin
gen_files_matrix() {
    local out_dir="$1" tiers="$2" prefix="${3:-f}"
    mkdir -p "$out_dir"
    local cnt=0
    # 直接按逗号拆 tiers，避免 IFS 局部污染
    local t sz sizes fn
    for t in ${tiers//,/ }; do
        sizes=$("size_set_${t}")
        for sz in $sizes; do
            fn="$out_dir/${prefix}_${t}_${sz}.bin"
            gen_file "$fn" "$sz"
            cnt=$((cnt + 1))
        done
    done
    sync
    log "gen_files_matrix: created $cnt files in $out_dir (tiers=$tiers)"
}

# ─── 制造碎片化空间 ────────────────────────────────────────────
# 在 dir 中先填 N 个 10MB 文件再间隔删除，制造空洞
# Usage: make_fragmented <dir> <num_filler_pairs>
make_fragmented() {
    local dir="$1" n="$2"
    mkdir -p "$dir"
    for i in $(seq 1 "$n"); do
        dd if=/dev/urandom of="$dir/filler_$i.bin" bs=1M count=10 status=none
    done
    sync
    for i in $(seq 1 2 "$n"); do
        rm -f "$dir/filler_$i.bin"
    done
    sync
    log "make_fragmented: $n filler pairs, $((n/2)) holes in $dir"
}

# ─── manifest 工具 ─────────────────────────────────────────────
# 记录目录下所有文件到 manifest
# Usage: record_dir <dir> <manifest>
record_dir() {
    local dir="$1" mani="$2"
    mkdir -p "$(dirname "$mani")"
    : > "$mani"
    while IFS= read -r -d '' f; do
        xfs_record "$f" "$mani"
    done < <(find "$dir" -type f -print0)
    log "record_dir: $(wc -l < "$mani") entries in $mani"
}

# ─── case 框架：每个用例顶部调用 case_init，结尾调用 case_done ──
case_init() {
    local case_id="$1"           # 例：M1.1_BMBT-cross-AG
    local milestone="${case_id%%.*}"      # M1
    CASE_ID="$case_id"
    CASE_LOG="$LOG_DIR/${case_id}_$(date +%Y%m%d_%H%M%S).log"
    CASE_MANI="$MANIFEST_DIR/${case_id}.mani"
    CASE_OUT="$RECOVER_BASE/$milestone/$case_id"
    mkdir -p "$LOG_DIR" "$MANIFEST_DIR" "$CASE_OUT"
    : > "$CASE_MANI"
    log "════════════════════════════════════════════════"
    log "  CASE: $case_id"
    log "  log : $CASE_LOG"
    log "  mani: $CASE_MANI"
    log "  out : $CASE_OUT"
    log "════════════════════════════════════════════════"
    CASE_T0=$(date +%s)
}

case_done() {
    local rc="${1:-0}"
    local elapsed=$(( $(date +%s) - CASE_T0 ))
    if [ "$rc" -eq 0 ]; then
        log "[$CASE_ID] PASS  (${elapsed}s)"
    else
        log "[$CASE_ID] FAIL  rc=$rc  (${elapsed}s)"
    fi
    return "$rc"
}

# ─── 召回率：按 tier 统计 manifest 中每个文件的恢复结果 ───────
# 假设 manifest 的 path 形如 .../<prefix>_<tier>_<size>.bin
# Usage: audit_recall <manifest> <recover_dir>
# 输出 markdown 表 + 整体百分比
audit_recall() {
    local mani="$1" rdir="$2"
    log "audit_recall: $mani vs $rdir"
    [ -d "$rdir" ] || { log "no recover dir"; return 1; }

    local rf_cache
    rf_cache=$(mktemp)
    find "$rdir" -type f > "$rf_cache"
    local rf_count
    rf_count=$(wc -l < "$rf_cache")
    log "recovered files: $rf_count"

    declare -A tier_total tier_ok
    while IFS='|' read -r ino size md5 path; do
        local fname tier
        fname=$(basename "$path")
        # 提取 tier (L0..L8)
        tier=$(echo "$fname" | grep -oE 'L[0-8]' | head -1)
        [ -z "$tier" ] && tier="UNK"
        tier_total[$tier]=$(( ${tier_total[$tier]:-0} + 1 ))

        # 在 rf_cache 中找：size>=orig 且前 size 字节 md5 匹配
        local found=""
        while read -r rf; do
            [ -z "$rf" ] && continue
            local rsize
            rsize=$(stat -c %s "$rf" 2>/dev/null || echo 0)
            [ "$rsize" -ge "$size" ] || continue
            local rmd5
            rmd5=$(head -c "$size" "$rf" 2>/dev/null | md5sum | awk '{print $1}')
            if [ "$rmd5" = "$md5" ]; then
                found="$rf"; break
            fi
        done < "$rf_cache"

        if [ -n "$found" ]; then
            tier_ok[$tier]=$(( ${tier_ok[$tier]:-0} + 1 ))
        fi
    done < "$mani"

    rm -f "$rf_cache"

    # 输出 markdown
    {
        echo
        echo "## Recall report  ($(date '+%F %T'))"
        echo "manifest: $mani"
        echo "recover : $rdir"
        echo
        echo "| Tier | Found / Total | Pct |"
        echo "|------|--------------:|----:|"
        local g_total=0 g_ok=0
        for tier in L0 L1 L2 L3 L4 L5 L6 L7 L8 UNK; do
            local t="${tier_total[$tier]:-0}"
            local o="${tier_ok[$tier]:-0}"
            [ "$t" -eq 0 ] && continue
            local pct=$(( o * 100 / t ))
            printf "| %-3s | %4d / %4d | %3d%% |\n" "$tier" "$o" "$t" "$pct"
            g_total=$((g_total + t))
            g_ok=$((g_ok + o))
        done
        local g_pct=0
        [ "$g_total" -gt 0 ] && g_pct=$(( g_ok * 100 / g_total ))
        echo "|**ALL**| **$g_ok / $g_total** | **${g_pct}%** |"
        echo
    }
}

log "lib/common.sh loaded"
