#!/bin/bash
# tc_inj_rmap_consistency.sh — D5: rmap consistency cross-check
#
# Coverage target: recover_rmap.c rmap_owner_record (leaf collection) +
# recover_correlate.c rmap_consistency_report (rmap-only inodes).
#
# Injection: on an rmapbt filesystem, create a file (rmap records its
# ino), copy its dinode into a free block with a patched fake di_ino, then
# destroy the original dinode's magic.  The victim is no longer a live
# inode but its blocks stay mapped: Pass 6 must rebuild it from RMAP
# (content identical), the report must list it as "rmap-only ... rebuilt",
# and Pass 7 must not export the fake-ino copy (its blocks are allocated).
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

sudo env INJ_PYDIR="$(cd "$(dirname "$0")/../../inject" && pwd)" python3 - "$DEV" "$VICTIM_INO" "$BSIZE" "$ISIZE" "$INOPB" "$FREE_START" <<'PY'
import sys, struct
import os; sys.dont_write_bytecode = True; sys.path.insert(0, os.environ["INJ_PYDIR"]); from xfs_crc import fix_crc, DINODE_CRC_OFF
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
fix_crc(dip, DINODE_CRC_OFF)
with open(dev, "r+b") as f:
    f.seek(free_start * bsize)
    f.write(dip)
    f.seek(victim_off)          # destroy the live dinode
    f.write(b"\0\0")
    f.flush()
print("[inj] injected stale dinode copy (fake ino 0x7fffffff) at byte %d" % (free_start*bsize))
PY

# Recover WITH physan (no -P) so the stale dinode is found, rmap on.
OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_d5
sudo rm -rf "$OUT"; mkdir -p "$OUT"
INJ_RC=0
( cd "$OUT" && sudo "$TOOL" -q -r -s -X -o "$OUT/RECOVER" "$DEV" ) > "$OUT/recover.log" 2>&1 || INJ_RC=$?
echo "[inj] rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed"; tail -15 "$OUT/recover.log"; exit 1; }

CONS="$OUT/RECOVER/rmap_consistency.txt"
[ -f "$CONS" ] || { echo "FAIL: rmap_consistency.txt not produced"; exit 1; }
echo "[inj] consistency report:"; sudo cat "$CONS"
sudo grep -q "rmap-only ino=$VICTIM_INO recovered" "$CONS" || \
	{ echo "FAIL: destroyed victim not reported as recovered rmap-only inode"; exit 1; }
# Journal (C4) or RMAP (C5) may rebuild it; either must be byte-exact.
want=$(python3 -c "import sys,hashlib;print(hashlib.sha256(b'victim-'*8192).hexdigest())")
sudo sh -c "sha256sum $OUT/RECOVER/files/${VICTIM_INO}_*" | grep -q "^$want" || \
	{ echo "FAIL: no byte-exact rebuild of the destroyed victim"; exit 1; }
# Without the journal the RMAP rebuild itself must be exact (EOF estimate).
sudo "$TOOL" -q -J -X -o "$OUT/NOJ" "$DEV" > "$OUT/noj.log" 2>&1
got=$(sudo sha256sum "$OUT/NOJ/files/${VICTIM_INO}_rmap.recovered" | cut -c1-64)
[ "$want" = "$got" ] || { echo "FAIL: RMAP rebuild content mismatch"; exit 1; }
# The fake-ino copy points at blocks still allocated to the victim: G2 must
# not export another owner's blocks under the copy's inode number.
sudo test ! -e "$OUT/RECOVER/files/2147483647_low.recovered" || \
	{ echo "FAIL: G2 exported allocated blocks for a stale copy"; exit 1; }

echo "[inj] PASS: D5 rmap consistency reports the rebuilt rmap-only inode"
