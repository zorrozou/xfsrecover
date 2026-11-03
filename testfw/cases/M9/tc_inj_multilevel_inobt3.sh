#!/bin/bash
# tc_inj_multilevel_inobt3.sh — R7: 3-level inobt recursion
#
# A real 3-level inobt needs >8M inodes per AG (impractical on test hw).
# We INJECT one: on a small V4 fs (no CRC, so raw block writes are valid),
# insert two new internal btree levels above the existing leaf root, making
# the tree 3 levels deep (root L2 -> internal L1 -> leaf L0).  xfsrecover
# must descend all 3 levels and scan the leaf's inodes (inodes_total >= the
# files we created).  Before R7 the walker only descended one level and
# would miss the leaf entirely -> inodes_total ~ 0.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
IMG=${XFSR_BASE:-/mnt/work}/inj_inobt3.img
MNT=${XFSR_BASE:-/mnt/work}/inj_inobt3_mnt
sudo mkdir -p "$MNT"
sudo rm -f "$IMG"; truncate -s 512M "$IMG"
LO=$(sudo losetup -f --show "$IMG")
# V4 (no CRC) so raw btree-block injection validates.
sudo mkfs.xfs -f -m crc=0 "$LO" >/dev/null 2>&1
sudo mount "$LO" "$MNT"
sudo chown "$(id -u):$(id -g)" "$MNT"
for i in $(seq 1 300); do echo x > "$MNT/f$i"; done
sudo sync; sudo umount "$MNT"

# Read the existing inobt root (leaf) agbno + first record startino via xfs_db.
read -r LEAF_AGbno STARTINO <<< "$(sudo xfs_db -r -c "agi 0" -c "print root" -c "addr root" -c "print recs[1].startino" "$LO" 2>/dev/null | \
    awk '/root =/ {r=$3} /startino/ {s=$3} END{print r, s}')"
echo "[inj] leaf_agbno=$LEAF_AGbno startino=$STARTINO"
[ -n "$LEAF_AGbno" ] && [ "$LEAF_AGbno" != "0" ] || { echo "FAIL: could not read inobt root"; sudo losetup -d "$LO"; exit 1; }

BSIZE=4096
# V4 xfs_btree_block short header = 16 bytes (magic/level/numrecs/leftsib/rightsib).
HDR=16
# inobt internal maxrecs = (bsize - hdr) / (key(4) + ptr(4))
MAXRECS=$(( (BSIZE - HDR) / 8 ))
# ptr[1] sits after the full key array: offset = HDR + MAXRECS*4
PTR_OFF=$(( HDR + MAXRECS * 4 ))
# Two free blocks near the end of the AG for the new internal levels.
AGBLOCKS=$(sudo xfs_db -r -c "sb 0" -c "print agblocks" "$LO" 2>/dev/null | awk '{print $3}')
INT1=$(( AGBLOCKS - 20 ))   # level-1 internal
INT2=$(( AGBLOCKS - 10 ))   # level-2 new root
echo "[inj] maxrecs=$MAXRECS ptr_off=$PTR_OFF int1_agbno=$INT1 int2_agbno=$INT2"

sudo python3 - "$LO" "$INT1" "$INT2" "$LEAF_AGbno" "$STARTINO" "$HDR" "$PTR_OFF" "$BSIZE" <<'PY'
import sys, struct
lo = sys.argv[1]
int1, int2, leaf, startino, hdr, ptr_off, bs = (int(x) for x in sys.argv[2:9])
INBT = 0x49414254   # XFS_IBT_MAGIC "IABT" (V4)
NULLSIB = 0xffffffff  # NULLAGNUMBER? use NULLAGBLOCK = 0xffffffff
def mkblock(level, child):
    b = bytearray(bs)
    struct.pack_into(">I", b, 0, INBT)        # bb_magic
    struct.pack_into(">H", b, 4, level)       # bb_level
    struct.pack_into(">H", b, 6, 1)           # bb_numrecs
    struct.pack_into(">I", b, 8, NULLSIB)     # bb_leftsib
    struct.pack_into(">I", b, 12, NULLSIB)    # bb_rightsib
    struct.pack_into(">I", b, hdr, startino)  # key[1].ir_startino
    struct.pack_into(">I", b, ptr_off, child) # ptr[1]
    return b
# Write level-1 internal (points to existing leaf) and level-2 root (points to int1).
with open(lo, "r+b") as f:
    f.seek(int1 * bs); f.write(mkblock(1, leaf))
    f.seek(int2 * bs); f.write(mkblock(2, int1))
    f.flush()
print("injected 2 internal blocks")
PY

# Point AGI at the new 3-level root.
sudo xfs_db -x -c "agi 0" -c "write root $INT2" -c "write level 3" "$LO" >/dev/null 2>&1
echo "[inj] AGI root=$INT2 level=3 (3-level inobt)"

OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_inobt3; sudo rm -rf "$OUT"; mkdir -p "$OUT"
sudo "$TOOL" -q -r -s -P -X -o "$OUT/RECOVER" "$LO" >"$OUT/log" 2>&1 || true
ITOT=$(grep -oE "Inodes scanned:[[:space:]]+[0-9]+" "$OUT/log" | grep -oE "[0-9]+")
echo "[inj] inodes_total=$ITOT (expect >= 300)"

pass=0; fail=0
check() { if [ "$1" = "$2" ]; then echo "[inj] PASS: $3"; pass=$((pass+1)); else echo "[inj] FAIL: $3 ($1 != $2)"; fail=$((fail+1)); fi; }
[ "${ITOT:-0}" -ge 300 ] && check 1 1 "3-level inobt descent scanned inodes (>=300)" || check 0 1 "3-level inobt descent (got ${ITOT:-0})"

sudo losetup -d "$LO" 2>/dev/null || true
sudo rm -f "$IMG"
echo "[inj] multilevel-inobt3: $pass passed, $fail failed"
[ "$fail" -eq 0 ] || exit 1
echo "[inj] PASS: R7 3-level inobt recursion"
