"""crc32c helpers for crafting valid V5 metadata in injection tests."""
_T = []
for i in range(256):
    c = i
    for _ in range(8):
        c = (c >> 1) ^ 0x82F63B78 if c & 1 else c >> 1
    _T.append(c)

def crc32c(data, crc=0xFFFFFFFF):
    for b in data:
        crc = _T[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return crc

def fix_crc(buf, crc_off):
    """Recompute an XFS CRC field (little-endian ~crc32c) in place."""
    buf[crc_off:crc_off + 4] = b"\0\0\0\0"
    v = crc32c(bytes(buf)) ^ 0xFFFFFFFF
    buf[crc_off:crc_off + 4] = v.to_bytes(4, "little")

DINODE_CRC_OFF = 100
