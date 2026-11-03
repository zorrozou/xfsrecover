#!/bin/bash
# tc_inj_v4_dir_ftype.sh — R3 V4+ftype directory entry sizing
#
# Deterministic positive test for the R3 fix in recover_dir.c: directory
# entry size must be gated on the sb FTYPE feature (not CRC).  A V4 fs with
# ftype=1 (mkfs default) has dir2 magic BUT filetype bytes in each entry.
#
# We craft a minimal V4 dir2 BLOCK-format block (magic 0x58443242 + 2
# ftype-bearing entries "file1"/"file2"), dd it into a free block on a V4
# fs, and assert C3 parses both entries (verbose "entries=2").  Sizing by
# the old v5/crc test would mis-step and extract 0 or 1.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
IMG=${XFSR_BASE:-/mnt/work}/inj_v4dir.img
MNT=${XFSR_BASE:-/mnt/work}/inj_v4dir_mnt
sudo mkdir -p "$MNT"
sudo rm -f "$IMG"; truncate -s 512M "$IMG"
LO=$(sudo losetup -f --show "$IMG")
# V4 + ftype=1 (mkfs default).
sudo mkfs.xfs -f -m crc=0 "$LO" >/dev/null 2>&1

# Craft a 4096-byte dir2 data block: magic + 16-byte hdr + 2 ftype entries.
python3 - <<PY
import struct
bs=4096
buf=bytearray(bs)
# magic XFS_DIR2_BLOCK_MAGIC = 0x58443242 (BE)
struct.pack_into(">I", buf, 0, 0x58443242)
# bestfree[3] + pad at 4..15 left zero
off=16  # sizeof(xfs_dir2_data_hdr_t)=16
def put_entry(off, ino, name, ftype):
    nb=name.encode()
    # inumber(8 BE) + namelen(1) + name + ftype(1) + tag(2 BE=off)
    struct.pack_into(">Q", buf, off, ino)
    buf[off+8]=len(nb)
    buf[off+9:off+9+len(nb)]=nb
    buf[off+9+len(nb)]=ftype
    struct.pack_into(">H", buf, off+9+len(nb)+1, off)
    # entsize = round_up(9 + namelen + 1(ftype) + 2(tag), 8)
    raw=9+len(nb)+1+2
    es=((raw+7)//8)*8
    return off+es
off=put_entry(off, 200, "file1", 1)
off=put_entry(off, 201, "file2", 1)
# trailing bytes zero -> parser hits namelen=0 and stops (count=2)
open("/tmp/inj_v4dir.bin","wb").write(buf)
PY

# Inject into a free block: AG0 agbno 100 (well past metadata).  Byte offset
# = agbno * bsize = 100 * 4096 = 409600.
sudo dd if=/tmp/inj_v4dir.bin of="$LO" bs=4096 seek=100 count=1 conv=notrunc 2>/dev/null

OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_v4dir; sudo rm -rf "$OUT"; mkdir -p "$OUT"
sudo "$TOOL" -r -s -P -X -o "$OUT/RECOVER" "$LO" 2>&1 | tee "$OUT/vlog" >/dev/null || true

pass=0; fail=0
check() { if [ "$1" = "$2" ]; then echo "[inj] PASS: $3"; pass=$((pass+1)); else echo "[inj] FAIL: $3 ($1 != $2)"; fail=$((fail+1)); fi; }

# C3 should have parsed the crafted dir2 block with 2 ftype entries.
line=$(grep "C3: dir block" "$OUT/vlog" 2>/dev/null | head -1)
echo "C3 line: $line"
echo "$line" | grep -q "entries=2" && check 1 1 "V4+ftype: C3 parsed 2 dir entries" || check 0 1 "V4+ftype: C3 parsed 2 dir entries"

sudo losetup -d "$LO" 2>/dev/null || true
sudo rm -f "$IMG"
echo "[inj] v4-dir-ftype: $pass passed, $fail failed"
[ "$fail" -eq 0 ] || exit 1
echo "[inj] PASS: R3 V4+ftype directory entry sizing"
