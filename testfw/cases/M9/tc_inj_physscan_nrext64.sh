#!/bin/bash
# tc_inj_physscan_nrext64.sh — R8: G2 physscan NREXT64 inode extent count
#
# recover_physscan.c read di_nextents via be32_to_cpu(dip->di_nextents),
# which for an NREXT64 inode reads only the HIGH 4 bytes of the 8-byte
# di_big_nextents union -> 0 for a small file -> G2 skipped the extent
# walk and missed the inode.  R8 uses dinode_get_nextents (handles the
# NREXT64 union).  This test injects a V3 inode with NREXT64 set and
# di_big_nextents=1 (8-byte BE; high 4 bytes = 0) + a real extent, and
# asserts G2 recovers it (old code would read nextents=0 and skip).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_phys_nrext64
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1

python3 -c "import sys; sys.stdout.buffer.write(b'nrext64-data-'*4096)" > "$MNT/victim"
VICTIM_INO=$(inj_ino_of "$MNT/victim")
echo "[inj] victim_ino=$VICTIM_INO"
sync
sudo umount "$MNT"

GEOM=$(sudo xfs_db -r -c "sb" -c "p blocksize inodesize inopblock" "$DEV" 2>/dev/null | awk '{print $3}' | tr '\n' ' ')
read BSIZE ISIZE INOPB <<<"$GEOM"
FREE_AGBNO=$(sudo xfs_db -r -c "agf 0" -c "addr bnoroot" -c "p recs[1]" "$DEV" 2>/dev/null | sed -n 's/^1:\[\([0-9]*\),.*/\1/p')
echo "[inj] bsize=$BSIZE isize=$ISIZE inopb=$INOPB free_agbno=$FREE_AGBNO"

# Copy victim dinode, patch di_ino (offset 152) to a fake ino, set NREXT64
# (di_flags2 @120 |= 0x10), and write di_big_nextents (8-byte BE @76) = 1.
sudo python3 - "$DEV" "$VICTIM_INO" "$BSIZE" "$ISIZE" "$INOPB" "$FREE_AGBNO" <<'PY'
import sys, struct
dev, vino = sys.argv[1], int(sys.argv[2])
bsize, isize, inopb, free_agbno = (int(x) for x in sys.argv[3:7])

agino = vino
victim_off = (agino // inopb) * bsize + (agino % inopb) * isize
with open(dev, "rb") as f:
    f.seek(victim_off)
    dip = bytearray(f.read(isize))

# patch di_ino (@152, 8B BE) to a fake ino Pass 2 never saw
patched = False
for off in range(0, isize - 7):
    if struct.unpack_from(">Q", dip, off)[0] == vino:
        struct.pack_into(">Q", dip, off, 0x7FFFFFFE)
        patched = True
        break
if not patched:
    print("FAIL: could not locate di_ino", file=sys.stderr); sys.exit(1)

# set NREXT64 flag in di_flags2 (@120, 8B BE)
flags2 = struct.unpack_from(">Q", dip, 120)[0]
struct.pack_into(">Q", dip, 120, flags2 | (1 << 4))   # XFS_DIFLAG2_NREXT64

# write di_big_nextents (@76, 8B BE) = 1.  High 4 bytes = 0 -> a bare
# be32(dip->di_nextents) reads 0 (the bug); dinode_get_nextents reads 1.
struct.pack_into(">Q", dip, 76, 1)

stale_off = free_agbno * bsize
with open(dev, "r+b") as f:
    f.seek(stale_off); f.write(dip); f.flush()
print("[inj] injected NREXT64 dinode (fake ino 0x7ffffffe, big_nextents=1)")
PY

OUT=/mnt/work/recover_out/inj_phys_nrext64
sudo rm -rf "$OUT"; mkdir -p "$OUT"
INJ_RC=0
( cd "$OUT" && sudo "$TOOL" -q -r -s -X -o "$OUT/RECOVER" "$DEV" ) > "$OUT/recover.log" 2>&1 || INJ_RC=$?
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed"; tail -20 "$OUT/recover.log"; exit 1; }

# G2 (Pass 7) should recover the stale NREXT64 inode (fake ino 0x7ffffffe)
# as files/<ino>_low.recovered — proving dinode_get_nextents read 1 extent.
if sudo test -f "$OUT/RECOVER/files/2147483646_low.recovered"; then
	echo "[inj] NREXT64 stale inode recovered (nextents read correctly)"
else
	echo "FAIL: NREXT64 stale dinode not recovered (nextents read as 0?)"
	sudo ls "$OUT/RECOVER/files/" 2>/dev/null | head
	exit 1
fi
echo "[inj] PASS: R8 physscan NREXT64 dinode_get_nextents"
