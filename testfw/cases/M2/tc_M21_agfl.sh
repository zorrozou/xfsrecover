#!/bin/bash
# M2.1 — AGFL 块识别
# AGFL 含 ~118 个 entry。我们不能凭空注入 AGFL，
# 但可以制造高活动让 freelist 充满（重复 alloc + free），然后看
# Pass 1 的 verbose 是否报告 "AG x AGFL: scanned N entries N>0"。

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M2.1_agfl-scan"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m21"
mkdir -p "$TGT"

# 制造大量 alloc/free 让 AGFL 活跃
log "stress: alloc/free big files"
for i in $(seq 1 30); do
    dd if=/dev/urandom of="$TGT/big_$i" bs=1M count=20 status=none
done
sync
for i in $(seq 1 2 30); do rm -f "$TGT/big_$i"; done
sync

rm -rf "$TGT"
sync; sleep 1
xfs_detach

log "running xfsrecover -r..."
# Keep verbose so AGFL log message is captured. Output is small enough.
( cd "$CASE_OUT" && sudo "$TOOL" -r -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

# 验证日志中出现 AGFL 扫描
hits=$(grep -E "AGFL: scanned [0-9]+ entries" "$CASE_LOG.recover" | grep -oE "scanned [0-9]+" | awk '{print $2}' | paste -sd+ | bc)
hits=${hits:-0}
log "AGFL entries scanned across AGs: $hits"

if [ "$hits" -lt 1 ]; then
    log "FAIL: no AGFL scans recorded"
    case_done 1; exit 1
fi
log "PASS: AGFL Pass 1 hook fired (hits=$hits)"
case_done 0
