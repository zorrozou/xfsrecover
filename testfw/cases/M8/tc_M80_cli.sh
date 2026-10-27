#!/bin/bash
# M8.0 — CLI 行为
#  -h / --help → exit 0 显示帮助
#  --version → exit 0 显示版本
#  -Z / unknown → exit 2 错误
#  无 device → exit 2

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M8.0_cli"

# -h
out=$("$TOOL" -h 2>&1) || true
if ! echo "$out" | grep -q "Usage:"; then
    log "FAIL: -h not showing Usage"; case_done 1; exit 1
fi
log "  -h shows Usage ✓"

# --version
out=$("$TOOL" --version 2>&1) || true
if ! echo "$out" | grep -q "xfsrecover"; then
    log "FAIL: --version not showing version"; case_done 1; exit 1
fi
log "  --version OK ✓"

# unknown option
"$TOOL" -Z /dev/null 2>/dev/null && rc=$? || rc=$?
if [ "$rc" -ne 2 ]; then
    log "FAIL: unknown opt rc=$rc (expected 2)"; case_done 1; exit 1
fi
log "  unknown option rc=2 ✓"

# missing device
"$TOOL" -r 2>/dev/null && rc=$? || rc=$?
if [ "$rc" -ne 2 ]; then
    log "FAIL: missing device rc=$rc (expected 2)"; case_done 1; exit 1
fi
log "  missing device rc=2 ✓"

# Invalid numeric values must fail before touching a source device.
for value in -1 0 1junk 18446744073709551615; do
    "$TOOL" -M "$value" /dev/null >/dev/null 2>&1 && rc=0 || rc=$?
    [ "$rc" -eq 2 ] || { log "FAIL: invalid -M accepted: $value"; exit 1; }
done
"$TOOL" -a 4294967297 /dev/null >/dev/null 2>&1 && rc=0 || rc=$?
[ "$rc" -eq 2 ] || exit 1

# -o output dir
TMPOUT=$(mktemp -d)
xfs_prepare_profile DEFAULT "$DEV_TINY"
echo dummy > "$TARGET_MNT/x"; sync; rm "$TARGET_MNT/x"; sync
xfs_detach
sudo "$TOOL" -q -r -s -J -o "$TMPOUT/myout" "$DEV_TINY" >/dev/null 2>&1
if [ ! -f "$TMPOUT/myout/manifest.json" ]; then
    log "FAIL: -o didn't redirect output"
    case_done 1; exit 1
fi
log "  -o custom output dir OK ✓"
sudo rm -rf "$TMPOUT"

case_done 0
