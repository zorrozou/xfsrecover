#!/bin/bash
# tc_inj_force_badmagic.sh — A7 -F (force) flag parsing
#
# Coverage target: the -F option in init.c.  -F was advertised ("Use -F to
# force a read attempt") but never parsed, so `force` stayed 0 and a
# filesystem with a corrupt superblock magic always exited at the SB check —
# the exact scenario a recovery tool must handle.
#
# mkfs an image, zero the SB magic (first 4 bytes), then:
#   - without -F: tool exits at the SB-magic check (rc!=0, "Use -F" message)
#   - with -F: tool proceeds past the magic check (no "Use -F" exit)
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
IMG=${XFSR_BASE:-/mnt/work}/inj_force.img
sudo rm -f "$IMG"; truncate -s 512M "$IMG"
LO=$(sudo losetup -f --show "$IMG")
sudo mkfs.xfs -f -m crc=1,reflink=1,rmapbt=1,finobt=1 "$LO" >/dev/null 2>&1
# 1) Only the primary SB magic is corrupt: the backup SBs give the geometry
#    and the tool proceeds without -F (salvage mode, structured scan).
sudo dd if=/dev/zero of="$LO" bs=1 count=4 conv=notrunc 2>/dev/null
OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_force; sudo rm -rf "$OUT"; mkdir -p "$OUT"
sudo "$TOOL" -q -s -P -X -o "$OUT/RECOVER0" "$LO" >"$OUT/backup.log" 2>&1 || \
	{ echo "FAIL: backup-SB run failed"; tail "$OUT/backup.log"; exit 1; }
grep -q "backup superblock found" "$OUT/backup.log" || { echo "FAIL: backup SB not used"; exit 1; }
echo "[inj] primary SB bad: backup SB used without -F"

# 2) Every SB copy destroyed: no geometry left, so -F is required.
inj_zero_all_sbs "$LO"
echo "=== without -F (expect exit at SB check) ==="
sudo "$TOOL" -q -r -s -P -X -o "$OUT/RECOVER1" "$LO" >"$OUT/nof.log" 2>&1 || true
grep -q "Use -F to force" "$OUT/nof.log" && echo "[inj] no-F: correctly refused (\"Use -F\")" \
	|| { echo "FAIL: no-F did not refuse bad-SB"; exit 1; }

echo "=== with -F (expect proceed past SB check) ==="
sudo "$TOOL" -q -r -s -F -P -X -o "$OUT/RECOVER2" "$LO" >"$OUT/force.log" 2>&1 || true
grep -q "Use -F to force" "$OUT/force.log" && { echo "FAIL: -F still hit the SB-check exit"; exit 1; }
echo "[inj] -F: proceeded past the SB-magic check"

sudo losetup -d "$LO" 2>/dev/null
echo "[inj] PASS: A7 -F parsed, bypasses the SB-magic refusal"
