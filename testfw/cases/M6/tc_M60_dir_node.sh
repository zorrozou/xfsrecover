#!/bin/bash
# M6.0 — dir3 LEAF/LEAFN/NODE/FREE magic 识别
#
# 创建 1500 文件目录（足够触发 NODE）→ 删除 → 跑 xfsrecover
# 验证：log 中出现 "C3: dir3 hash/node magic=..." 或 "dir free-idx"

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M6.0_dir3-hash-node"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m60"
mkdir -p "$TGT"

log "creating 1500 files (triggers dir B+tree NODE)..."
for i in $(seq 1 1500); do
    echo "x" > "$TGT/f_$(printf '%04d' $i).txt"
done
sync
INO_DIR=$(stat -c %i "$TGT")
log "dir inode = $INO_DIR"
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"

# 验证目录使用 BTREE 格式
fmt=$(sudo xfs_db -r "$DEV_TINY" -c "inode $INO_DIR" -c "p core.format" 2>/dev/null | head -1)
log "  $fmt (expecting BTREE=3)"

rm -rf "$TGT"
sync
xfs_detach

log "running xfsrecover -r..."
( cd "$CASE_OUT" && sudo "$TOOL" -r "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1
rc=$?
[ "$rc" -eq 0 ] || { log "FAIL: rc=$rc"; case_done 1; exit 1; }

log "looking for dir3 hash/node hits..."
hash_hits=$(grep -E "dir3 hash/node|dir free-idx" "$CASE_LOG.recover" | wc -l)
log "  hash/node/free hits: $hash_hits"

if [ "$hash_hits" -lt 1 ]; then
    log "FAIL: no dir3 hash/node block recognized"
    case_done 1; exit 1
fi
log "PASS: dir3 hash/node/free magic recognized"
case_done 0
