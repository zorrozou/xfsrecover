#!/bin/bash
# tc_inj_physscan_nrext64.sh — R8: G2 stale copy in the NREXT64 layout.
#
# Same as tc_inj_physscan_stale, but the planted copy uses the large extent
# count layout: XFS_DIFLAG2_NREXT64 set, the 64-bit data extent count at
# byte 24 and the 32-bit field at byte 76 zeroed.  A bare be32(di_nextents)
# read would see 0 extents; dinode_get_nextents must see 1.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_phys_nrext64
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1
python3 -c "import sys; sys.stdout.buffer.write(b'nrext64-data-'*4096)" > "$MNT/victim"
inj_stale_copy "$MNT/victim" 2147483646 --nrext64

( cd "$OUT" && sudo "$TOOL" -q -s -J -X -o "$OUT/RECOVER" "$DEV" ) > "$OUT/recover.log" 2>&1 || \
	{ echo "FAIL: crashed"; tail -20 "$OUT/recover.log"; exit 1; }
got=$(sudo sha256sum "$OUT/RECOVER/files/2147483646_low.recovered" 2>/dev/null | cut -c1-64)
[ "$got" = "$INJ_STALE_SHA" ] || { echo "FAIL: NREXT64 stale dinode not recovered (nextents read as 0?)"; exit 1; }
echo "[inj] PASS: NREXT64 extent count read from byte 24"
