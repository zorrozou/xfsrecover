#!/bin/bash
# M7.0 — refcountbt 解析 + reflink 共享段输出
#
# 创建 2 对 cp --reflink 文件 → fsync → 看 refcountbt 中应有 refcount=2 段
# 运行 xfsrecover -r → 验证 refcount_dump.txt 中含 refcount > 1 记录

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M7.0_refcountbt-walk"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m70"
mkdir -p "$TGT"

# 写 source 文件
dd if=/dev/urandom of="$TGT/src.bin" bs=1M count=4 status=none
sync

# 用 cp --reflink 创建共享文件（XFS reflink=1）
cp --reflink=always "$TGT/src.bin" "$TGT/cp1.bin"
cp --reflink=always "$TGT/src.bin" "$TGT/cp2.bin"
sync
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"

# 检查 refcountbt 内容
log "refcountbt records before unmount:"
sudo xfs_db -r "$DEV_TINY" -c "agf 0" -c "addr refcntroot" -c "p" 2>/dev/null \
    | grep -E "magic|recs\[|refcount" | head -10 | tee -a "$CASE_LOG" || true

xfs_detach

log "running xfsrecover -r..."
( cd "$CASE_OUT" && sudo "$TOOL" -r "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1
rc=$?
[ "$rc" -eq 0 ] || { log "FAIL: rc=$rc"; case_done 1; exit 1; }

# 验证 refcount_dump.txt 存在
RD="$CASE_OUT/RECOVER/refcount_dump.txt"
sudo cp "$RD" /tmp/m70_refc.txt
sudo chown ubuntu:ubuntu /tmp/m70_refc.txt
log "refcount_dump.txt content:"
head -20 /tmp/m70_refc.txt | tee -a "$CASE_LOG"

# 验证：至少有一条 refcount >= 2 记录（cp --reflink 后 src/cp1/cp2 三引用）
high_rc=$(awk '/refcount=([2-9]|[0-9][0-9]+)/ {n++} END{print n+0}' /tmp/m70_refc.txt)
log "records with refcount >= 2: $high_rc"

if [ "$high_rc" -lt 1 ]; then
    log "FAIL: no refcount > 1 records in dump (reflink not detected)"
    case_done 1; exit 1
fi
log "PASS: refcountbt walk produced $high_rc shared records"
case_done 0
