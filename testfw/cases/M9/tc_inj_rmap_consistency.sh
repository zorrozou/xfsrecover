#!/bin/bash
# tc_inj_rmap_consistency.sh — D5: rmap consistency cross-check
#
# Coverage target: recover_rmap.c rmap_owner_record (leaf collection) +
# recover_correlate.c rmap_consistency_report (orphaned + missing-rmap).
#
# Injection: on an rmapbt filesystem, create a file (rmap records its
# ino), then inject a stale dinode COPY with a patched fake di_ino into a
# free block — the physical scan (Pass 7) recovers the fake ino, but the
# rmap btree only records the ORIGINAL ino.  The cross-check flags the
# fake ino as "missing-rmap" (recovered, no rmap data extents).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_d5
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

python3 -c "import sys;sys.stdout.buffer.write(b'victim-'*8192)" > "$MNT/victim"  # 48 KiB
VICTIM_INO=$(inj_ino_of "$MNT/victim")
echo "[inj] victim_ino=$VICTIM_INO"
sync
sudo umount "$MNT"

# Locate the victim dinode, copy it to a free block with a patched fake ino.
GEOM=$(sudo xfs_db -r -c "sb" -c "p blocksize inodesize inopblock" "$DEV" 2>/dev/null | awk '{print $3}' | tr '\n' ' ')
read BSIZE ISIZE INOPB <<<"$GEOM"
FREE_START=$(sudo xfs_db -r -c "agf 0" -c "addr bnoroot" -c "p recs[1]" "$DEV" 2>/dev/null | sed -n 's/^1:\[\([0-9]*\),.*/\1/p')
echo "[inj] bsize=$BSIZE isize=$ISIZE inopb=$INOPB free=$FREE_START"

sudo python3 - "$DEV" "$VICTIM_INO" "$BSIZE" "$ISIZE" "$INOPB" "$FREE_START" <<'PY'
import sys, struct
dev, vino, bsize, isize, inopb, free_start = (sys.argv[1], int(sys.argv[2]),
	int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), int(sys.argv[6]))
agino = vino
agbno = agino // inopb
slot = agino % inopb
victim_off = agbno * bsize + slot * isize
with open(dev, "rb") as f:
    f.seek(victim_off)
    dip = bytearray(f.read(isize))
# patch di_ino (8-byte BE == vino) to a fake ino
for off in range(0, isize - 7):
    if struct.unpack_from(">Q", dip, off)[0] == vino:
        struct.pack_into(">Q", dip, off, 0x7FFFFFFF)
        break
with open(dev, "r+b") as f:
    f.seek(free_start * bsize)
    f.write(dip)
    f.flush()
print("[inj] injected stale dinode copy (fake ino 0x7fffffff) at byte %d" % (free_start*bsize))
PY

# Recover WITH physan (no -P) so the stale dinode is found, rmap on.
OUT=/mnt/work/recover_out/inj_d5
sudo rm -rf "$OUT"; mkdir -p "$OUT"
INJ_RC=0
( cd "$OUT" && sudo "$TOOL" -q -r -s -X -o "$OUT/RECOVER" "$DEV" ) > "$OUT/recover.log" 2>&1 || INJ_RC=$?
echo "[inj] rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed"; tail -15 "$OUT/recover.log"; exit 1; }

CONS="$OUT/RECOVER/rmap_consistency.txt"
[ -f "$CONS" ] || { echo "FAIL: rmap_consistency.txt not produced"; exit 1; }
echo "[inj] consistency report:"; sudo cat "$CONS"
# The fake ino (2147483647) was recovered by physan but has no rmap → missing-rmap.
sudo grep -q "missing-rmap ino=2147483647" "$CONS" || \
	{ echo "FAIL: fake ino not flagged as missing-rmap"; exit 1; }

echo "[inj] PASS: D5 rmap consistency flagged missing-rmap for stale-injected ino"
