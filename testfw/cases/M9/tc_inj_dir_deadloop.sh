#!/bin/bash
# tc_inj_dir_deadloop.sh — A4 dir-block unused-entry length guard
#
# Coverage target: the new guard in recover_dir.c that rejects a zero or
# overflowing unused-entry length (plan A4).  Without it, a corrupt dir
# data block with freetag 0xffff + length 0 makes `offset += 0` forever
# -> infinite loop (hang).
#
# Inject a crafted XFS_DIR3_DATA_MAGIC block whose body is 0xffff 0x0000
# repeated (every freetag sees length 0), dd it into a free block, and run
# recovery under a timeout.  PASS = completes within the timeout; FAIL =
# timeout (the deadloop).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_dirdl
INJ_SIZE_MB=512 inject_init inj_dirdl
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1
sudo umount "$MNT"

# Find a free block in AG 0 from the BNO free-space btree (its first leaf
# record's startblock).  That block is free and will be scanned by Pass 3.
FSB=$(sudo xfs_db -r "$DEV" -c "agf 0" -c "addr bnoroot" -c "p recs[1]" 2>/dev/null \
	| sed -n 's/^1:\[\([0-9]*\),.*/\1/p')
echo "[inj] free block (AG0 agbno, = absolute fsb)=$FSB"
[ -n "$FSB" ] || { echo "FAIL: could not locate a free block"; exit 1; }

# Craft a 4 KiB dir3 data block: magic at 0, then 0xffff 0x0000 repeated
# (every freetag sees length 0 -> offset += 0 -> infinite loop w/o the guard).
rm -f /tmp/inj_dir.bin   # avoid sticky-dir denial on stale root-owned file
python3 - <<PYEOF > /tmp/inj_dir.bin
import struct, sys
bs=4096
b=struct.pack(">I", 0x58444433)        # XFS_DIR3_DATA_MAGIC
pat=b"\xff\xff\x00\x00"
b=(b + pat * ((bs - len(b)) // 4))[:bs]
sys.stdout.buffer.write(b)
PYEOF
sudo dd if=/tmp/inj_dir.bin of="$DEV" bs=4096 seek="$FSB" count=1 conv=notrunc 2>/dev/null

# Run under a hard timeout: the OLD code hangs (offset += 0); the fixed
# code breaks out of the loop and finishes.
mkdir -p "$OUT"
timeout 60 sudo "$TOOL" -q -r -s -P -X -o "$OUT/RECOVER" "$DEV" > "$OUT/recover.log" 2>&1
rc=$?
echo "[inj] xfsrecover rc=$rc (124 = timeout/deadloop)"
[ "$rc" -eq 0 ] || { echo "FAIL: did not complete cleanly (rc=$rc; deadloop?)"; exit 1; }
echo "[inj] PASS: A4 dir unused-entry length guard prevented the deadloop"
