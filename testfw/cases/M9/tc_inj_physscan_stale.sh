#!/bin/bash
# tc_inj_physscan_stale.sh — G2 (Pass 7) stale dinode copy.
#
# A file is deleted (its data blocks become free but keep their bytes); a
# copy of its dinode with a fake inode number survives in another free
# block.  Pass 3 must collect the copy and Pass 7 must rebuild the file from
# it, byte-exact, as files/<fake>_low.recovered.  Strict mode (-s) requires
# the copy's CRC to be valid, which the fixture guarantees.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_phys_stale
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1
python3 -c "import sys; sys.stdout.buffer.write(b'victim-data-'*4096)" > "$MNT/victim"
inj_stale_copy "$MNT/victim" 2147483647

( cd "$OUT" && sudo "$TOOL" -q -s -J -X -o "$OUT/RECOVER" "$DEV" ) > "$OUT/recover.log" 2>&1 || \
	{ echo "FAIL: crashed"; tail -20 "$OUT/recover.log"; exit 1; }
got=$(sudo sha256sum "$OUT/RECOVER/files/2147483647_low.recovered" 2>/dev/null | cut -c1-64)
[ "$got" = "$INJ_STALE_SHA" ] || { echo "FAIL: stale dinode not recovered byte-exact"; sudo ls "$OUT/RECOVER/files"; exit 1; }
echo "[inj] PASS: stale dinode copy rebuilt the deleted file byte-exact"
