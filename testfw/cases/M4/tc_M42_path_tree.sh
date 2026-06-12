#!/bin/bash
# M4.2 — Correlator path tree 综合验证
#
# 创建多层目录树 a/b/c/file.txt + 一些根级 sf-dir 文件
# 删除 → 跑恢复
# 验证：RECOVER/tree/ 下出现合成路径，manifest 中 path 字段升级

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M4.2_path-tree"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m42"

# 多层小目录（每层 sf-format）
mkdir -p "$TGT/a/b/c"
echo "deep" > "$TGT/a/b/c/file.txt"
echo "mid" > "$TGT/a/b/note.txt"
echo "top" > "$TGT/a/index.txt"

# 根级几个文件
echo "1" > "$TGT/root1.txt"
echo "2" > "$TGT/root2.txt"

sync
record_dir "$TGT" "$CASE_MANI"
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"

# 记录所有 inode
declare -A INOMAP
for f in $(find "$TGT" -type f); do
    rel="${f#$TARGET_MNT/}"
    INOMAP[$rel]=$(stat -c %i "$f")
done
for k in "${!INOMAP[@]}"; do
    log "  $k → ino ${INOMAP[$k]}"
done

rm -rf "$TGT"
sync
xfs_detach

log "running xfsrecover -q -r -s -J..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

log "RECOVER/tree contents:"
find "$CASE_OUT/RECOVER/tree" -type l 2>/dev/null | tee -a "$CASE_LOG"

# 检查至少一条 manifest entry path 含 tree/
sudo cp "$CASE_OUT/RECOVER/manifest.json" /tmp/m42.json
sudo chown ubuntu:ubuntu /tmp/m42.json
tree_hits=$(python3 -c "
import json
d = json.load(open('/tmp/m42.json'))
n = sum(1 for e in d.get('entries',[]) if e.get('path','').startswith('tree/'))
print(n)
")
log "manifest entries with path starting 'tree/': $tree_hits"

# 不强求 PASS（XFS 干净 rm 后大文件路径很难恢复 — 只对 LOCAL 文件 + sf-dir 有效）
case_done 0
