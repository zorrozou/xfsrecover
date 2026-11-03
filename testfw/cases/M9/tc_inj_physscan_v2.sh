#!/bin/bash
# tc_inj_physscan_v2.sh — R9: G2 on a V4 filesystem (V2 inodes, no di_ino).
#
# The stale V2 dinode copy carries no inode number, so Pass 7 derives one
# from the copy's position: (agblocks - 2) * inopblock for slot 0 of the
# planted block.  The rebuilt file must be byte-exact.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_phys_v2
trap inject_done EXIT
inject_mkfs -m crc=0   # V4 -> V2 inodes (no di_ino)
python3 -c "import sys; sys.stdout.buffer.write(b'v2-phys-data-'*4096)" > "$MNT/victim"
inj_stale_copy "$MNT/victim" -
read BSIZE INOPB AGBLOCKS <<<"$(sudo xfs_db -r -c "sb" -c "p blocksize inopblock agblocks" "$DEV" | awk '{print $3}' | tr '\n' ' ')"
EXPECTED_INO=$(( (AGBLOCKS - 2) * INOPB ))
echo "[inj] expected position-derived ino = $EXPECTED_INO"

( cd "$OUT" && sudo "$TOOL" -q -J -X -o "$OUT/RECOVER" "$DEV" ) > "$OUT/recover.log" 2>&1 || \
	{ echo "FAIL: crashed"; tail -20 "$OUT/recover.log"; exit 1; }
got=$(sudo sha256sum "$OUT/RECOVER/files/${EXPECTED_INO}_low.recovered" 2>/dev/null | cut -c1-64)
[ "$got" = "$INJ_STALE_SHA" ] || { echo "FAIL: V2 inode not recovered at expected position-derived ino"; sudo ls "$OUT/RECOVER/files"; exit 1; }
echo "[inj] PASS: V2 stale dinode recovered with position-derived ino"
