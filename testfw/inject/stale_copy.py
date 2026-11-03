#!/usr/bin/env python3
"""Plant a stale copy of a (since deleted) file's dinode in free space.

usage: stale_copy.py capture <dev> <ino> <out.bin>
       stale_copy.py plant <dev> <in.bin> <fake_ino|-> <target_byte> [--nrext64] [--v2]

capture: save the raw dinode of <ino> (AG 0 only, as the fixtures use small
         inode numbers) before the file is deleted.
plant:   write the saved dinode at <target_byte> (a free block), optionally
         with a different di_ino, converted to the NREXT64 large-extent layout
         (count in the 8-byte field at byte 24, byte 76 zeroed), and with a
         valid CRC so strict mode (-s) accepts it.  --v2 leaves V2 inodes
         alone (no di_ino/CRC on V4 filesystems).
"""
import os, struct, sys
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from xfs_crc import fix_crc, DINODE_CRC_OFF

def geometry(dev):
    with open(dev, "rb") as f:
        sb = f.read(512)
    bsize = struct.unpack_from(">I", sb, 4)[0]
    isize = struct.unpack_from(">H", sb, 104)[0]
    return bsize, isize

def main():
    cmd, dev = sys.argv[1], sys.argv[2]
    bsize, isize = geometry(dev)
    if cmd == "capture":
        ino, out = int(sys.argv[3]), sys.argv[4]
        inopb = bsize // isize
        off = (ino // inopb) * bsize + (ino % inopb) * isize
        with open(dev, "rb") as f:
            f.seek(off)
            open(out, "wb").write(f.read(isize))
        return
    src, fake, target = sys.argv[3], sys.argv[4], int(sys.argv[5])
    dip = bytearray(open(src, "rb").read())
    v3 = dip[4] == 3
    if v3 and fake != "-":
        struct.pack_into(">Q", dip, 152, int(fake))
    flags2 = struct.unpack_from(">Q", dip, 120)[0] if v3 else 0
    if "--nrext64" in sys.argv and not flags2 & (1 << 4):
        n = struct.unpack_from(">I", dip, 76)[0]
        struct.pack_into(">Q", dip, 120, flags2 | (1 << 4))
        struct.pack_into(">Q", dip, 24, n)
        struct.pack_into(">I", dip, 76, 0)
    if "--nrext64" in sys.argv:
        # the layout under test: 64-bit count at 24, 32-bit field at 76 == 0
        assert struct.unpack_from(">Q", dip, 24)[0] > 0
        assert struct.unpack_from(">I", dip, 76)[0] == 0
    if v3:
        fix_crc(dip, DINODE_CRC_OFF)
    with open(dev, "r+b") as f:
        f.seek(target)
        f.write(dip)

if __name__ == "__main__":
    main()
