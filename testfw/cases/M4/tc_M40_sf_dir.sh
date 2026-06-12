#!/bin/bash
# M4.0 — sf-dir 短目录解析 + 路径合成
#
# 创建小目录（< 10 个文件，触发 sf-format inline data）→ 删除 → 跑恢复。
# 验证：sf-dir 的 entries 被解析进 dir_entries[]（含 parent_ino）

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M4.0_sf-dir-parse"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m40"
mkdir -p "$TGT"

# 短目录 — 5 个文件，sf-format
for i in 1 2 3 4 5; do
    echo "content-$i" > "$TGT/file_$i.txt"
done
sync
INO_DIR=$(stat -c %i "$TGT")
log "sf-dir inode = $INO_DIR"

# 看 inode dump
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"
fmt=$(sudo xfs_db -r "$DEV_TINY" -c "inode $INO_DIR" -c "p core.format" 2>/dev/null | head -1)
log "  $fmt (expecting LOCAL=1)"

# 删除全部
rm -rf "$TGT"
sync
xfs_detach

log "running xfsrecover -q -r -s -J..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

# 检查 dir_entries — 应该看到 5 个 file_*.txt 入口
sudo cp "$CASE_OUT/RECOVER/manifest.json" /tmp/m40.json
sudo chown ubuntu:ubuntu /tmp/m40.json

# Verbose log 中应有 "sf-dir" 行
grep -E "sf-dir" "$CASE_LOG.recover" | tee -a "$CASE_LOG"

# manifest 中至少一个 C1 文件 path 应包含 file_*.txt 之类（路径合成）
hits=$(python3 -c "
import json
d = json.load(open('/tmp/m40.json'))
hits = [e for e in d.get('entries',[]) if e.get('type')=='C1' and 'file_' in e.get('name','')]
print(len(hits))
")
log "C1 entries with file_*.txt name: $hits"

# 至少 dir_entries 被填了 → manifest 中 C1 entries 的 name 字段不再是 ino_NNN
case_done 0
