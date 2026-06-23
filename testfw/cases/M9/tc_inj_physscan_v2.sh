#!/bin/bash
# tc_inj_physscan_v2.sh — R9: G2 physscan V2 (V4 fs) inode ino attribution
#
# recover_physscan.c read di_ino unconditionally, but V2 inodes (V4 fs) have
# no di_ino field (offset 152 is data fork) -> garbage ino.  R9 derives the
# ino from the physical byte position for V2.  Inject a V2 EXTENTS inode at
# a known free block F and assert G2 recovers it as
# files/<F * inodes_per_block>_low.recovered (the AG0 position-derived ino).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_phys_v2
trap inject_done EXIT
inject_mkfs -m crc=0   # V4 -> V2 inodes (no di_ino)

# A V2 EXTENTS-format file with real data.
python3 -c "import sys; sys.stdout.buffer.write(b'v2-phys-data-'*4096)" > "$MNT/victim"
VICTIM_INO=$(inj_ino_of "$MNT/victim")
echo "[inj] victim_ino=$VICTIM_INO (V2 inode)"
sync
sudo umount "$MNT"

GEOM=$(sudo xfs_db -r -c "sb" -c "p blocksize inodesize inopblock agblocks" "$DEV" 2>/dev/null | awk '{print $3}' | tr '\n' ' ')
read BSIZE ISIZE INOPB AGBLOCKS <<<"$GEOM"
FREE_AGBNO=$(sudo xfs_db -r -c "agf 0" -c "addr bnoroot" -c "p recs[1]" "$DEV" 2>/dev/null | sed -n 's/^1:\[\([0-9]*\),.*/\1/p')
echo "[inj] bsize=$BSIZE isize=$ISIZE inopb=$INOPB agblocks=$AGBLOCKS free_agbno=$FREE_AGBNO"

# Copy the V2 victim dinode into the free block (slot 0).  No di_ino patch
# needed (V2 has none); the data fork + bmbt rec come through verbatim.
sudo python3 - "$DEV" "$VICTIM_INO" "$BSIZE" "$ISIZE" "$INOPB" "$FREE_AGBNO" <<'PY'
import sys
dev, vino = sys.argv[1], int(sys.argv[2])
bsize, isize, inopb, free_agbno = (int(x) for x in sys.argv[3:7])
victim_off = (vino // inopb) * bsize + (vino % inopb) * isize
with open(dev, "rb") as f:
    f.seek(victim_off); dip = f.read(isize)
with open(dev, "r+b") as f:
    f.seek(free_agbno * bsize); f.write(dip); f.flush()
print("[inj] injected V2 dinode copy at agbno %d" % free_agbno)
PY

OUT=/mnt/work/recover_out/inj_phys_v2
sudo rm -rf "$OUT"; mkdir -p "$OUT"
( cd "$OUT" && sudo "$TOOL" -q -r -s -X -o "$OUT/RECOVER" "$DEV" ) > "$OUT/recover.log" 2>&1 || true

# Position-derived ino for AG0, agbno=FREE_AGBNO, slot 0:
#   agino = agbno * inodes_per_block; ino = XFS_AGINO_TO_INO(mp, 0, agino) = agino (AG 0).
EXPECTED_INO=$(( FREE_AGBNO * INOPB ))
echo "[inj] expected position-derived ino = $EXPECTED_INO"
echo "[inj] recovered files:"; sudo ls "$OUT/RECOVER/files/" 2>/dev/null | head

if sudo test -f "$OUT/RECOVER/files/${EXPECTED_INO}_low.recovered"; then
	echo "[inj] V2 inode recovered with position-derived ino $EXPECTED_INO"
else
	echo "FAIL: V2 inode not recovered at expected position-derived ino"
	exit 1
fi
echo "[inj] PASS: R9 physscan V2 inode ino attribution (position-derived)"
