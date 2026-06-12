#!/bin/bash
# M5.0 — journal 路径不再 segfault
#
# 重现 M2 期间观察到的 segfault 触发条件：
# 大量 alloc/free 让 journal/RMAP 含活跃记录，然后跑 xfsrecover 不带 -J

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M5.0_journal-no-segfault"

xfs_prepare_profile DEFAULT "$DEV_TINY"

mkdir -p "$TARGET_MNT/m5"
for i in 1 2 3 4 5; do
    dd if=/dev/urandom of="$TARGET_MNT/m5/big_$i" bs=1M count=20 status=none
done
sync
for i in 1 3 5; do
    rm -f "$TARGET_MNT/m5/big_$i"
done
sync
rm -rf "$TARGET_MNT/m5"
sync
xfs_detach

log "running xfsrecover (full pass, no -J) → expecting clean exit..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1
rc=$?
log "exit rc=$rc"

if [ "$rc" -ne 0 ]; then
    log "FAIL: xfsrecover exited non-zero ($rc) — segfault may be back"
    case_done 1; exit 1
fi

# 检查 manifest 完整性
[ -s "$CASE_OUT/RECOVER/manifest.json" ] || {
    log "FAIL: manifest empty"; case_done 1; exit 1
}
sudo cat "$CASE_OUT/RECOVER/manifest.json" | python3 -c "import sys,json; json.load(sys.stdin)" || {
    log "FAIL: manifest is not valid JSON"; case_done 1; exit 1
}

log "PASS: journal scan completed cleanly, manifest valid"
case_done 0
