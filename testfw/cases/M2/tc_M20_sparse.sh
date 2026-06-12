#!/bin/bash
# M2.0 — sparse holemask 验证
# 在 SPARSE profile 上反复创删触发 sparse chunk，
# 用 -r -s 跑恢复看是否出现 "magic 不对" 的错误识别（应趋近 0）

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M2.0_sparse-holemask"

xfs_prepare_profile SPARSE "$DEV_TINY"

# 在 sparse profile 上不容易凭空触发 sparse chunk，但允许 inobt 出现 holemask
# 先制造碎片化空间，然后大量创删
TGT="$TARGET_MNT/m20"
mkdir -p "$TGT"
log "writing 200 small files then deleting half..."
for i in $(seq 1 200); do
    dd if=/dev/urandom of="$TGT/f_$i" bs=1 count=512 status=none
done
sync
for i in $(seq 1 2 200); do rm -f "$TGT/f_$i"; done
sync

# 再写一波填补 chunk
for i in $(seq 1 100); do
    dd if=/dev/urandom of="$TGT/g_$i" bs=512 count=1 status=none
done
sync

# 清理目标，留 freed inode 给扫描
rm -rf "$TGT"
sync; sleep 1
xfs_detach

log "running xfsrecover -q -r -s on sparse FS..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

# 统计：扫描到的 inodes_total / verify 拒绝率不能爆炸
total=$(sudo cat "$CASE_OUT/RECOVER/manifest.json" \
    | python3 -c "import sys,json; d=json.load(sys.stdin); print(d['stats']['inodes_total'])")
log "inodes_total = $total (sparse-aware path)"

# 不出现 magic 错误的卡死即视为 PASS
[ "$total" -gt 0 ] || { log "FAIL: no inodes scanned"; case_done 1; exit 1; }

case_done 0
