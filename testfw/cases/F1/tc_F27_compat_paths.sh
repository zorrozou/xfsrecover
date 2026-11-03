#!/bin/bash
# TAG: compat paths
# tc_F27_compat_paths.sh — names and paths of deleted files across on-disk
# formats (runs testfw/compat/matrix.sh on a subset).  Paths come from
# freed directory blocks, journal buffer items (logged directory blocks,
# possibly multi-block), and padded short-form forks in inode items.
set -u
TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
W=${XFSR_BASE:-/tmp}/f27
out=$(bash "$(dirname "$0")/../../compat/matrix.sh" "$TOOL" "$W" default v4 bs1k dir64k isize2k normap)
echo "$out"
bad=$(echo "$out" | awk 'NR > 1 && ($2 != 0 || $3 != substr($3, index($3, "/") + 1) "/" substr($3, index($3, "/") + 1) || $4 != substr($3, index($3, "/") + 1))' | wc -l)
[ "$bad" -eq 0 ] && { sudo rm -rf "$W"; echo "[f27] PASS"; } || { echo "[f27] FAIL: $bad configs (kept $W)"; exit 1; }
