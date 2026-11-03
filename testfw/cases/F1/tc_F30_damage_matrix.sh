#!/bin/bash
# TAG: corruption reformat
# tc_F30_damage_matrix.sh — damage types where everything must come back
# (exact content and original path), run through testfw/compat/damage.sh.
set -u
TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
W=${XFSR_BASE:-/tmp}/f30
out=$(bash "$(dirname "$0")/../../compat/damage.sh" "$TOOL" "$W" \
	root_inode dir_blocks inode_chunk1pct log_zeroed_dirty tail_10pct)
echo "$out"
bad=$(echo "$out" | awk 'NR > 1 { split($3, a, "/"); if ($2 != 0 || a[1] != a[2] || $4 != a[2]) print }' | wc -l)
# reformatted over by btrfs/vfat: >= 95% of the files with their paths
out2=$(bash "$(dirname "$0")/../../compat/damage.sh" "$TOOL" "$W" reformat_btrfs reformat_vfat reformat_xfs_crc0)
echo "$out2" | tail -n +2
bad2=$(echo "$out2" | awk 'NR > 1 { split($3, a, "/"); if ($2 != 0 || a[1] * 100 < a[2] * 95) print }' | wc -l)
sudo rm -rf "$W"
[ "$bad" -eq 0 ] && [ "$bad2" -eq 0 ] && echo "[f30] PASS" || { echo "[f30] FAIL"; exit 1; }
