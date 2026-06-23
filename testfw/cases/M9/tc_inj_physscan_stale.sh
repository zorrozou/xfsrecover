#!/bin/bash
# tc_inj_physscan_stale.sh — cover recover_physscan.c "found stale inode" path
#
# Coverage target: recover_physscan.c lines 172-295 — the branch where
# Pass 7 finds a plausible dinode in free space that Pass 2 did NOT recover,
# builds a recovered_inode_t, walks its extents, and outputs a
# "_stale.recovered" file.  tc_inj_physscan_pass7 covers the scan loop;
# this case covers the candidate-found path.
#
# Injection: copy a real EXTENTS-format inode's bytes (valid magic/uuid/
# extent map) into a free block with a patched di_ino that Pass 2 never
# saw, so phys_already_recovered() is false and physan recovers it as a
# DEL_LOW stale inode.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_phys_stale
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1

# A victim file with one real extent.
python3 -c "import sys; sys.stdout.buffer.write(b'victim-data-'*4096)" > "$MNT/victim"
VICTIM_INO=$(inj_ino_of "$MNT/victim")
echo "[inj] victim_ino=$VICTIM_INO"
sync
sudo umount "$MNT"

# Geometry + a free block to host the stale copy.
GEOM=$(sudo xfs_db -r -c "sb" \
	-c "p blocksize inodesize inopblock agcount agblocks" "$DEV" 2>/dev/null \
	| awk '{print $3}' | tr '\n' ' ')
read BSIZE ISIZE INOPB AGCOUNT AGBLOCKS <<<"$GEOM"
FREE_AGBNO=$(sudo xfs_db -r -c "agf 0" -c "addr bnoroot" -c "p recs[1]" "$DEV" 2>/dev/null \
	| sed -n 's/^1:\[\([0-9]*\),.*/\1/p')
echo "[inj] bsize=$BSIZE isize=$ISIZE inopb=$INOPB agcount=$AGCOUNT free_agbno=$FREE_AGBNO"

# Locate the victim dinode's byte offset on the device, copy it, patch
# di_ino to a fake value Pass 2 never recovered, write to the free block.
sudo python3 - "$DEV" "$VICTIM_INO" "$BSIZE" "$ISIZE" "$INOPB" "$FREE_AGBNO" <<'PY'
import sys, struct
dev = sys.argv[1]
vino = int(sys.argv[2])
bsize, isize, inopb, free_agbno = (int(x) for x in sys.argv[3:7])

# victim inode byte offset (AG 0 — victim ino is small)
agino = vino
agbno = agino // inopb
slot  = agino % inopb
victim_off = agbno * bsize + slot * isize

with open(dev, "rb") as f:
    f.seek(victim_off)
    dip = bytearray(f.read(isize))

# find di_ino field (8-byte BE == vino) and patch to a fake ino
patched = False
for off in range(0, isize - 7):
    if struct.unpack_from(">Q", dip, off)[0] == vino:
        struct.pack_into(">Q", dip, off, 0x7FFFFFFF)  # fake ino
        patched = True
        break
if not patched:
    print("FAIL: could not locate di_ino in victim dinode", file=sys.stderr)
    sys.exit(1)

# write the stale copy into the free block (first isize slot)
stale_off = free_agbno * bsize
with open(dev, "r+b") as f:
    f.seek(stale_off)
    f.write(dip)
    f.flush()
print("[inj] wrote stale dinode copy (fake ino 0x7fffffff) at byte %d" % stale_off)
PY

OUT=/mnt/work/recover_out/inj_phys_stale
sudo rm -rf "$OUT"; mkdir -p "$OUT"
INJ_RC=0
( cd "$OUT" && sudo "$TOOL" -q -r -s -X -o "$OUT/RECOVER" "$DEV" ) \
	> "$OUT/recover.log" 2>&1 || INJ_RC=$?
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -20 "$OUT/recover.log"; exit 1; }

# The stale dinode (fake ino 0x7fffffff, DEL_LOW tier) should be recovered
# via recover_output_inode as files/<ino>_low.recovered.
if sudo test -f "$OUT/RECOVER/files/2147483647_low.recovered"; then
	echo "[inj] stale inode recovered: files/2147483647_low.recovered"
else
	echo "FAIL: stale dinode not recovered by physan"
	sudo ls "$OUT/RECOVER/files/" 2>/dev/null | head
	exit 1
fi

echo "[inj] PASS: physan stale-inode path exercised (found + recovered)"
