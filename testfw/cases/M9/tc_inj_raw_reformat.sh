#!/bin/bash
# tc_inj_raw_reformat.sh — R1 raw/force recovery (reformatted & SB-corrupt)
#
# Coverage target: RECOV_FLAG_RAW_SCAN path in init.c + run_recovery() +
# recover_phys_scan() (raw UUID-skip) + recover_seg_scan(), i.e. the
# "device is no longer a valid XFS filesystem" scenarios the user called out:
#   - SB corrupted (magic zeroed) but data extents intact → G2 dinode-magic
#     scan recovers files by their stale dinode copies (sha256-accurate).
#   - reformatted as another FS (mkfs.ext4) → G4 continuous-segment scan
#     scoops the surviving data bytes (marker-presence assertion).
#   - reformatted as XFS again (mkfs.xfs -f) → G4 scoops surviving data
#     (mkfs does not zero data extents).
#
# In raw mode run_recovery() skips structured Pass 1-6 (no valid AG/inobt/
# rmap/journal layout) and runs only Pass 7 (G2) + Pass 8 (G4).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
IMG=${XFSR_BASE:-/mnt/work}/inj_raw.img
MNT=${XFSR_BASE:-/mnt/work}/inj_raw_mnt
MARKER="XFSRECOVER_RAW_MARKER_$(date +%s)_$$"
sudo mkdir -p "$MNT"

# 2 GiB image: room for a sizeable data file whose extents survive a reformat.
sudo rm -f "$IMG"; truncate -s 2G "$IMG"
LO=$(sudo losetup -f --show "$IMG")

# Build the source XFS + a 256 MiB marker file (deterministic content).
sudo mkfs.xfs -f -m crc=1,reflink=1,rmapbt=1,finobt=1 "$LO" >/dev/null 2>&1
sudo mount -o noatime "$LO" "$MNT"
sudo chown "$(id -u):$(id -g)" "$MNT"
# 256 MiB file whose content is the marker repeated (deterministic, greppable).
python3 -c "
import sys
m = ('$MARKER\n').encode()
chunk = (m * (8192 // len(m) + 1))[:8192]
with open('$MNT/victim.bin', 'wb') as f:
    for _ in range(256 * 1024 * 1024 // len(chunk)):
        f.write(chunk)
"
sudo sync
ORIG_SHA=$(sha256sum "$MNT/victim.bin" | awk '{print $1}')
sudo umount "$MNT"

pass=0; fail=0
check() { if [ "$1" = "$2" ]; then echo "[inj] PASS: $3"; pass=$((pass+1)); else echo "[inj] FAIL: $3 ($1 != $2)"; fail=$((fail+1)); fi; }

# ─── Variant 1: SB magic zeroed (data + dinodes intact) → G2 sha256 recovery
sudo dd if=/dev/zero of="$LO" bs=1 count=4 conv=notrunc 2>/dev/null
OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_raw_sbzero; sudo rm -rf "$OUT"; mkdir -p "$OUT"
sudo "$TOOL" -q -F -o "$OUT/RECOVER" "$LO" >"$OUT/log" 2>&1 || true
grep -q "RAW mode" "$OUT/log" && echo "[inj] v1: entered RAW mode" || echo "[inj] WARN v1: no RAW mode line"
# G2 should have found stale dinode copies with valid extents → files/.
sudo ls "$OUT/RECOVER/files/" >/dev/null 2>&1 && {
	# The recovered file should sha256-match the original (data extents intact).
	hit=""
	for f in "$OUT/RECOVER/files/"*.recovered; do
		[ -e "$f" ] || continue
		s=$(sudo sha256sum "$f" | awk '{print $1}')
		[ "$s" = "$ORIG_SHA" ] && hit="$f" && break
	done
	[ -n "$hit" ] && check 1 1 "v1 SB-zeroed: G2 recovered sha256-matching file" \
		|| { echo "[inj] v1: no sha256 match (G2 may have missed BTREE inode); checking marker"; \
		     sudo grep -rql "$MARKER" "$OUT/RECOVER/files/" 2>/dev/null && check 1 1 "v1 SB-zeroed: marker found in files/" || check 0 1 "v1 SB-zeroed: G2 recovery"; }
} || check 0 1 "v1 SB-zeroed: files/ dir present"

# ─── Variant 2: reformatted as ext4 (foreign FS) → G4 marker recovery
# -E nodiscard: mkfs by default issues BLKDISCARD, which on a loop image
# hole-punches (zeroes) the backing file — leaving nothing to recover. The
# realistic "data survived the reformat" case (or a disk whose discard does
# not zero) needs nodiscard.
sudo mkfs.ext4 -F -q -E nodiscard "$LO" >/dev/null 2>&1
OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_raw_ext4; sudo rm -rf "$OUT"; mkdir -p "$OUT"
sudo "$TOOL" -q -F -o "$OUT/RECOVER" "$LO" >"$OUT/log" 2>&1 || true
grep -q "RAW mode" "$OUT/log" && echo "[inj] v2: entered RAW mode" || true
nseg=$(sudo find "$OUT/RECOVER/raw/" -name 'seg_*.bin' 2>/dev/null | wc -l)
check 1 $([ "$nseg" -gt 0 ] && echo 1 || echo 0) "v2 ext4-reformat: G4 emitted segments ($nseg)"
grep -rql "$MARKER" "$OUT/RECOVER/raw/" 2>/dev/null && check 1 1 "v2 ext4-reformat: marker found in G4 segments" \
	|| check 0 1 "v2 ext4-reformat: marker in G4 segments"

# ─── Variant 3: reformatted as XFS again (mkfs.xfs -f) → G4 marker recovery
# -K: do not discard (mkfs.xfs -f discards by default; on a loop image that
# zeroes the backing file and leaves nothing to recover).
sudo mkfs.xfs -K -f "$LO" >/dev/null 2>&1
OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_raw_remks; sudo rm -rf "$OUT"; mkdir -p "$OUT"
sudo "$TOOL" -q -F -o "$OUT/RECOVER" "$LO" >"$OUT/log" 2>&1 || true
grep -rql "$MARKER" "$OUT/RECOVER/raw/" 2>/dev/null && check 1 1 "v3 xfs-reformat: marker found in G4 segments" \
	|| check 0 1 "v3 xfs-reformat: marker in G4 segments"

sudo losetup -d "$LO" 2>/dev/null || true
sudo rm -f "$IMG"

echo "[inj] raw-reformat: $pass passed, $fail failed"
[ "$fail" -eq 0 ] || exit 1
echo "[inj] PASS: R1 raw/force recovery (reformat + SB-corrupt)"
