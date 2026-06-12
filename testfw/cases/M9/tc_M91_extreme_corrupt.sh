#!/bin/bash
# M9.1 — 综合极端损坏鲁棒性
#
# - 写少量文件
# - 抹掉 AGI / AGF 之类元数据
# - 跑 xfsrecover 看是否 clean exit (即使大部分通道失败)

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M9.1_extreme-corrupt"

xfs_prepare_profile DEFAULT "$DEV_TINY"
mkdir -p "$TARGET_MNT/m91"
echo "data1" > "$TARGET_MNT/m91/f1.txt"
dd if=/dev/urandom of="$TARGET_MNT/m91/f2.bin" bs=1M count=1 status=none
sync
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"
xfs_detach

# 抹 AG 1 的 AGI（每 AG sector 2 是 AGI）
# AG 1 起始 = 1 * agblocks * 4096 = 1 * 655360 * 4096 byte
AGSIZE=$(sudo xfs_db -r "$DEV_TINY" -c "sb 0" -c "p agblocks" 2>&1 | head -1 | awk '{print $3}')
AG1_BASE=$((AGSIZE * 4096))
AGI_OFF=$((AG1_BASE + 2 * 512))  # sector 2

log "wiping AGI at AG 1 (byte offset $AGI_OFF)..."
sudo dd if=/dev/zero of="$DEV_TINY" bs=512 count=1 \
    seek=$((AGI_OFF / 512)) conv=notrunc 2>&1 | tail -2

log "running xfsrecover -q -r -s -J -N ..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s -J -N "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1
rc=$?
log "exit rc=$rc"

# 不强求恢复成功，只要不 crash
if [ "$rc" -ne 0 ]; then
    log "FAIL: xfsrecover crashed under extreme corruption (rc=$rc)"
    case_done 1; exit 1
fi

# manifest 应该可读
sudo cat "$CASE_OUT/RECOVER/manifest.json" | python3 -c "import sys,json; json.load(sys.stdin)" || {
    log "FAIL: manifest is not valid JSON"; case_done 1; exit 1
}

log "PASS: program survived extreme corruption (AGI wiped) with valid manifest"
case_done 0
