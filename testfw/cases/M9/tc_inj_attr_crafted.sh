#!/bin/bash
# tc_inj_attr_crafted.sh — cover recover_attr.c symlink + attr-leaf paths
#
# Coverage target: recover_attr.c recover_symlink_process (V5 path,
# sl_bytes decode) and recover_attr_leaf_process (entry loop, LOCAL and
# remote branches).  tc_inj_attr_blocks relies on rm orphaning these
# blocks, but on a small busy fs they get reused/lost, leaving the leaf
# entry loop uncovered.  Here we CRAFT valid-header blocks directly into
# free blocks so Pass 3 dispatches them regardless of fs state.
#
# Crafted blocks carry no valid CRC, so recovery runs WITHOUT -s (B6
# strict mode would skip bad-CRC blocks); non-strict counts the mismatch
# and still processes them.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_attr_craft
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1

# Touch a file so the bno tree has known free blocks, then unmount.
echo x > "$MNT/seed"; sync; sudo umount "$MNT"

# Pick two free blocks in AG 0 (from the first free extent: start, start+1).
BSIZE=$(sudo xfs_db -r -c "sb" -c "p blocksize" "$DEV" 2>/dev/null | awk '{print $3}')
FREE_START=$(sudo xfs_db -r -c "agf 0" -c "addr bnoroot" -c "p recs[1]" "$DEV" 2>/dev/null \
	| sed -n 's/^1:\[\([0-9]*\),.*/\1/p')
SYM_AGBNO=$FREE_START
XAT_AGBNO=$((FREE_START + 1))
echo "[inj] bsize=$BSIZE sym_agbno=$SYM_AGBNO xat_agbno=$XAT_AGBNO"

# Craft a V5 symlink block + a V5 attr-leaf block (with one LOCAL and one
# remote entry) and write each into a free block.
sudo python3 - "$DEV" "$BSIZE" "$SYM_AGBNO" "$XAT_AGBNO" <<'PY'
import sys, struct
dev, bsize, sym_agbno, xat_agbno = (sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]))

# ── Symlink block (XFS_SYMLINK_MAGIC) ──
# xfs_dsymlink_hdr: sl_magic(4)@0 sl_offset(4)@4 sl_bytes(4)@8 sl_crc(4)@12
#   sl_uuid(16)@16 sl_owner(8)@32 sl_blkno(8)@40 sl_lsn(8)@48  = 56 bytes
SYM_MAGIC = 0x58534c4d
target = b"/a/long/symlink/target/path"
sym = bytearray(bsize)
struct.pack_into(">I", sym, 0, SYM_MAGIC)
struct.pack_into(">I", sym, 8, len(target))   # sl_bytes
sym[56:56+len(target)] = target
with open(dev, "r+b") as f:
    f.seek(sym_agbno * bsize); f.write(sym); f.flush()

# ── Attr leaf block (XFS_ATTR3_LEAF_MAGIC at offset 8) ──
# da3_blkinfo: forw(4)@0 back(4)@4 magic(2)@8 pad(2)@10 crc(4)@12 blkno(8)@16
#   lsn(8)@24 uuid(16)@32 owner(8)@48  = 56
# attr3_leaf_hdr: info(56) count(2)@56 usedbytes(2)@58 firstused(2)@60
#   holes(1)@62 pad1(1)@63 freemap[3]*4@64 pad2(4)@76  = 80
# entries at offset 80: each {hashval(2) nameidx(2) flags(1) pad(1)} = 6 bytes
ATTR3_LEAF_MAGIC = 0x3bee
XFS_ATTR_LOCAL = 0x01
hdr_size = 80
xat = bytearray(bsize)
struct.pack_into(">H", xat, 8, ATTR3_LEAF_MAGIC)   # da_blkinfo.magic
struct.pack_into(">Q", xat, 48, 12345)              # owner

# LOCAL entry: name "myattr" (6), value 4 bytes -> name_local at block bottom
#   name_local: valuelen(2) namelen(1) nameval[] ; sizeof = 4 (nameval[1])
local_name = b"myattr"
local_rec = struct.pack(">HB", 4, len(local_name)) + local_name + b"VALU"  # valuelen,namelen,name,value
# bounds check in code: nameidx + 3 + namelen + valuelen <= bsize
local_idx = bsize - len(local_rec)
# REMOTE entry: name "bigattr" (7)
#   name_remote: valueblk(4) valuelen(4) namelen(1) name[] ; sizeof = 10
remote_name = b"bigattr"
remote_rec = struct.pack(">IIB", 99, 4096, len(remote_name)) + remote_name
remote_idx = local_idx - len(remote_rec) - 4   # gap below local

count = 2
struct.pack_into(">H", xat, 56, count)
# entries at offset 80, each 8 bytes: hashval(4) nameidx(2) flags(1) pad(1)
e0 = struct.pack(">IHBB", 0, local_idx, XFS_ATTR_LOCAL, 0)
e1 = struct.pack(">IHBB", 0, remote_idx, 0, 0)
xat[hdr_size:hdr_size+len(e0)] = e0
xat[hdr_size+len(e0):hdr_size+len(e0)+len(e1)] = e1
# name records at the bottom
xat[remote_idx:remote_idx+len(remote_rec)] = remote_rec
xat[local_idx:local_idx+len(local_rec)] = local_rec

with open(dev, "r+b") as f:
    f.seek(xat_agbno * bsize); f.write(xat); f.flush()
print("[inj] crafted symlink + attr-leaf blocks")
PY

OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_attr_craft
sudo rm -rf "$OUT"; mkdir -p "$OUT"
INJ_RC=0
# NO -s (crafted blocks have bad CRC; strict would skip).  -P -X for speed.
( cd "$OUT" && sudo "$TOOL" -q -r -P -X -o "$OUT/RECOVER" "$DEV" ) \
	> "$OUT/recover.log" 2>&1 || INJ_RC=$?
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -20 "$OUT/recover.log"; exit 1; }

# Symlink + attr-leaf outputs must exist.
SYM=$(sudo find "$OUT/RECOVER/symlinks" -type f 2>/dev/null | head -1)
XAT=$(sudo find "$OUT/RECOVER/xattr" -name "attr_*.txt" -type f 2>/dev/null | head -1)
echo "[inj] symlink out: ${SYM:-<none>}"
echo "[inj] xattr-leaf out: ${XAT:-<none>}"
[ -n "$SYM" ] || { echo "FAIL: symlink block not dispatched"; exit 1; }
[ -n "$XAT" ] || { echo "FAIL: attr leaf block not dispatched"; exit 1; }
# The leaf file should list both the local and remote entries.
sudo cat "$XAT" 2>/dev/null
grep -q "local" "$XAT" 2>/dev/null && grep -q "remote" "$XAT" 2>/dev/null || \
	{ echo "FAIL: leaf entries not decoded (local/remote)"; exit 1; }

echo "[inj] PASS: C7 symlink + attr-leaf (local+remote) paths covered"
