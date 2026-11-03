#!/usr/bin/env python3
"""Plant crafted stale dinode copies (V5, valid CRC) for G2 branch tests.

usage: craft_dinodes.py <dev> <template.bin> <expect.json>
template.bin: a captured real dinode of this filesystem (gives UUID etc.).
Writes, near the end of AG 0 (free on a nearly empty fs):
  data blocks D0..D3 with known content, one BMBT leaf block L, and one
  block of five dinodes:
    0x7ffffff0  LOCAL regular file (inline bytes)
    0x7ffffff1  BTREE, bmdr root is a leaf (level 0) mapping D0, D1
    0x7ffffff2  BTREE, level-1 root -> leaf L mapping D2, D3
    0x7ffffff3  EXTENTS, di_size larger than the device (must be rejected)
    0x7ffffff4  EXTENTS, one good extent (D0) + one beyond the device (PARTIAL)
expect.json records the expected sha256 per fake inode.
"""
import hashlib, json, os, struct, sys
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from xfs_crc import fix_crc, DINODE_CRC_OFF

dev, tmpl_path, expect_path = sys.argv[1:4]
with open(dev, "rb") as f:
    sb = f.read(512)
bs = struct.unpack_from(">I", sb, 4)[0]
dblocks = struct.unpack_from(">Q", sb, 8)[0]
agblocks = struct.unpack_from(">I", sb, 84)[0]
isize = struct.unpack_from(">H", sb, 104)[0]
uuid = sb[32:48]
tmpl = bytearray(open(tmpl_path, "rb").read())

def rec(off, blk, cnt):
    l0 = (off << 9) | (blk >> 43)
    l1 = ((blk & ((1 << 43) - 1)) << 21) | cnt
    return struct.pack(">QQ", l0, l1)

base = agblocks - 12          # AG 0: fsblock == agbno
D = [base + i for i in range(4)]
L = base + 5
INO_BLK = base + 7
content = [bytes([0x41 + i]) * bs for i in range(4)]

def dinode(ino, fmt, size, nextents, fork, gen=None, lsn=None):
    d = bytearray(tmpl)
    if gen is not None: struct.pack_into(">I", d, 92, gen)
    if lsn is not None: struct.pack_into(">Q", d, 112, lsn)   # di_lsn
    struct.pack_into(">H", d, 2, 0o100644)          # regular file
    d[5] = fmt
    struct.pack_into(">I", d, 16, 1)                # nlink (stale copy)
    struct.pack_into(">Q", d, 56, size)
    struct.pack_into(">Q", d, 64, nextents)         # nblocks (approx)
    struct.pack_into(">I", d, 76, nextents)
    flags2 = struct.unpack_from(">Q", d, 120)[0] & ~(1 << 4)
    struct.pack_into(">Q", d, 120, flags2)          # no NREXT64: count at 76
    struct.pack_into(">Q", d, 24, 0)
    d[82] = 0                                       # forkoff: no attr fork
    d[83] = 2
    struct.pack_into(">H", d, 80, 0)                # anextents
    struct.pack_into(">Q", d, 152, ino)
    d[176:] = bytes(isize - 176)
    d[176:176 + len(fork)] = fork
    fix_crc(d, DINODE_CRC_OFF)
    return bytes(d)

litino = isize - 176
maxrecs = (litino - 4) // 16
inodes, expect = [], {}
text = b"inline regular file data, 40 bytes...!\n"
inodes.append(dinode(0x7ffffff0, 1, len(text), 0, text))
expect[0x7ffffff0] = hashlib.sha256(text).hexdigest()
fork = struct.pack(">HH", 0, 2) + rec(0, D[0], 1) + rec(1, D[1], 1)
inodes.append(dinode(0x7ffffff1, 3, 2 * bs, 2, fork))
expect[0x7ffffff1] = hashlib.sha256(content[0] + content[1]).hexdigest()
fork = bytearray(struct.pack(">HH", 1, 1)) + bytes(litino - 4)
struct.pack_into(">Q", fork, 4, 0)                  # key[1] = offset 0
struct.pack_into(">Q", fork, 4 + maxrecs * 8, L)    # ptr[1] = leaf L
inodes.append(dinode(0x7ffffff2, 3, 2 * bs, 2, bytes(fork)))
expect[0x7ffffff2] = hashlib.sha256(content[2] + content[3]).hexdigest()
inodes.append(dinode(0x7ffffff3, 2, dblocks * bs * 4, 1, rec(0, D[0], 1)))
inodes.append(dinode(0x7ffffff4, 2, 2 * bs, 2,
                     rec(0, D[0], 1) + rec(1, (8 << 40) | 5, 1)))
expect["partial"] = 0x7ffffff4
# two incarnations of one inode number (gen 7 -> D2, gen 8 -> D3) plus an
# older copy of gen 8 (-> D0) that must lose against the newer one
inodes.append(dinode(0x7ffffff5, 2, bs, 1, rec(0, D[2], 1), gen=7, lsn=0x100000010))
inodes.append(dinode(0x7ffffff5, 2, bs, 1, rec(0, D[3], 1), gen=8, lsn=0x100000020))
inodes.append(dinode(0x7ffffff5, 2, bs, 1, rec(0, D[0], 1), gen=8, lsn=0x100000005))
expect["gens"] = {"7": hashlib.sha256(content[2]).hexdigest(),
                  "8": hashlib.sha256(content[3]).hexdigest()}
expect["rejected"] = 0x7ffffff3

leaf = bytearray(bs)
struct.pack_into(">IHH", leaf, 0, 0x424d4133, 0, 2)          # BMA3 leaf
struct.pack_into(">QQQQ", leaf, 8, 2**64 - 1, 2**64 - 1, L * (bs // 512), 0)
leaf[40:56] = uuid           # sb_uuid (no META_UUID feature: metadata uses it)
struct.pack_into(">Q", leaf, 56, 0x7ffffff2)
leaf[72:72 + 32] = rec(0, D[2], 1) + rec(1, D[3], 1)
fix_crc(leaf, 64)

blk = bytearray(bs)
for i, d in enumerate(inodes):
    blk[i * isize:(i + 1) * isize] = d
with open(dev, "r+b") as f:
    for i in range(4):
        f.seek(D[i] * bs); f.write(content[i])
    f.seek(L * bs); f.write(leaf)
    f.seek(INO_BLK * bs); f.write(blk)
json.dump({str(k): v for k, v in expect.items()}, open(expect_path, "w"))
print("planted %d crafted dinodes at block %d" % (len(inodes), INO_BLK))
