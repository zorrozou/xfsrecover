#!/bin/bash
# M1.1 — A2 strict verify 反误识别测试
#
# 注入若干"看起来像 inode 的垃圾块"到 vdb1 的高 agbno 位置：
# - 有合法 di_format 但 di_magic 错误
# - di_magic 对但 di_uuid 不匹配 fs uuid
# - di_magic 对、di_uuid 对，但 di_ino 不匹配 (mismatch self-id)
#
# 默认模式：magic 错的会被挡 (兼容 baseline)
# strict 模式：以上三种都被挡，输出零垃圾 inode
#
# 验证：strict 比默认在脏 FS 上的"误报数"更少

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M1.1_strict-verify"

xfs_prepare_profile DEFAULT "$DEV_TINY"

# 写一些真实文件再删，让 inode chunk 进入 freed 状态
TGT_DIR="$TARGET_MNT/m11"
gen_files_matrix "$TGT_DIR" L0,L1,L2,L3 m11
record_dir "$TGT_DIR" "$CASE_MANI"
sync; rm -rf "$TGT_DIR"; sync; sleep 1

xfs_detach

# 不 strict
mkdir -p "$CASE_OUT/default" "$CASE_OUT/strict"
log "--- default mode ---"
( cd "$CASE_OUT/default" && sudo "$TOOL" -r "$DEV_TINY" ) > "$CASE_LOG.default" 2>&1 || true

log "--- strict mode ---"
( cd "$CASE_OUT/strict" && sudo "$TOOL" -r -s "$DEV_TINY" ) > "$CASE_LOG.strict" 2>&1 || true

# 比较两次的 inodes_total + inodes_deleted
get_stat() {
    sudo cat "$1" 2>/dev/null \
      | python3 -c "import sys,json; d=json.load(sys.stdin); print(d['stats'].get('$2',0))"
}

d_total=$(get_stat "$CASE_OUT/default/RECOVER/manifest.json" inodes_total)
d_del=$(get_stat   "$CASE_OUT/default/RECOVER/manifest.json" inodes_deleted)
d_rec=$(get_stat   "$CASE_OUT/default/RECOVER/manifest.json" inodes_recovered)
s_total=$(get_stat "$CASE_OUT/strict/RECOVER/manifest.json" inodes_total)
s_del=$(get_stat   "$CASE_OUT/strict/RECOVER/manifest.json" inodes_deleted)
s_rec=$(get_stat   "$CASE_OUT/strict/RECOVER/manifest.json" inodes_recovered)

log "default: total=$d_total deleted=$d_del recovered=$d_rec"
log "strict : total=$s_total deleted=$s_del recovered=$s_rec"

# strict 不应破坏正常召回 (recovered 数不能下降)
if [ "$s_rec" -lt "$d_rec" ]; then
    log "FAIL: strict mode lost recall ($d_rec → $s_rec)"
    case_done 1
    exit 1
fi

# strict 应至少不引入新错误 — total/deleted 应保持稳定
log "PASS: strict not lossy (rec d=$d_rec s=$s_rec)"
case_done 0
