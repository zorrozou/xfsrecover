#!/bin/bash
# M3.1 — 直接把合成 BMBT 块写入 vdb1 自由块，验证 C2 路径 + bb_owner 解析
#
# 1) 干净 mkfs
# 2) 用 Python 构造一个合法 V5 BMBT leaf 块（含 1 条 extent rec + bb_owner=999）
# 3) dd 写到 vdb1 一个空闲 agbno（AG 1 高位）
# 4) 跑 xfsrecover -r -s -J，看 manifest 中是否有 C2 ino=999 条目

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M3.1_bmbt-injection"

xfs_prepare_profile DEFAULT "$DEV_TINY"
# xfs_prepare_profile 已经 mount 了；让 BNO/AGI 落盘
echo "warm" > "$TARGET_MNT/dummy"
sync; rm "$TARGET_MNT/dummy"; sync
xfs_detach

# 计算注入位置：AG 1 偏移 50000 (远在元数据之后)
AGSIZE_BLK=$(sudo xfs_db -r "$DEV_TINY" -c "sb 0" -c "p agblocks" 2>/dev/null \
    | head -1 | awk '{print $3}')
log "AG size = $AGSIZE_BLK blocks"
INJECT_AG=1
INJECT_AGBNO=50000
INJECT_FSB=$(( AGSIZE_BLK * INJECT_AG + INJECT_AGBNO ))
INJECT_OFFSET=$(( INJECT_FSB * 4096 ))
log "Injection: AG=$INJECT_AG agbno=$INJECT_AGBNO FSB=$INJECT_FSB byte_offset=$INJECT_OFFSET"

# 用 python 构造合成 BMBT leaf 块
AGBLKLOG=$(sudo xfs_db -r "$DEV_TINY" -c "sb 0" -c "p agblklog" 2>/dev/null | awk '{print $3}')
export DEV_TINY AGBLKLOG INJECT_AG INJECT_AGBNO  # propagate into the python heredoc below
# known content for the orphan extent
python3 -c "import sys; sys.stdout.buffer.write(b'M31-orphan-bmbt!' * 2560)" > /tmp/m31_data.bin
sudo dd if=/tmp/m31_data.bin of="$DEV_TINY" bs=4096 seek=$((INJECT_FSB + 1)) conv=notrunc status=none
WANT_SHA=$(sha256sum < /tmp/m31_data.bin | cut -c1-64)
python3 - <<PYEOF > /tmp/bmbt_block.bin
import struct, sys, uuid, os

BLOCK_SIZE = 4096
XFS_BMAP_CRC_MAGIC = 0x424d4133  # 'BMA3'

# Read FS UUID
import subprocess
fs_uuid = subprocess.check_output(
    ["sudo","blkid","-s","UUID","-o","value", os.environ["DEV_TINY"]]
).decode().strip()
print(f"FS UUID: {fs_uuid}", file=sys.stderr)

# xfs_btree_block long-form header (V5):
#   __be32 bb_magic            offset 0
#   __be16 bb_level            offset 4
#   __be16 bb_numrecs          offset 6
#   __be64 bb_leftsib          offset 8
#   __be64 bb_rightsib         offset 16
#   __be64 bb_blkno            offset 24
#   __be64 bb_lsn              offset 32
#   uuid_t bb_uuid (16B)       offset 40
#   __be64 bb_owner            offset 56
#   __le32 bb_crc              offset 64
#   __be32 bb_pad              offset 68
# Total header = 72 bytes
# Then bmbt_rec[0] starts at offset 72, each record = 16 bytes

OWNER_INO = 999

block = bytearray(BLOCK_SIZE)
struct.pack_into(">I", block, 0, XFS_BMAP_CRC_MAGIC)        # bb_magic
struct.pack_into(">H", block, 4, 0)                          # bb_level (leaf)
struct.pack_into(">H", block, 6, 1)                          # bb_numrecs = 1
struct.pack_into(">Q", block, 8, 0xFFFFFFFFFFFFFFFF)         # leftsib NULL
struct.pack_into(">Q", block, 16, 0xFFFFFFFFFFFFFFFF)        # rightsib NULL
struct.pack_into(">Q", block, 24, 0)                          # bb_blkno (will set below)
struct.pack_into(">Q", block, 32, 0)                          # lsn
block[40:56] = uuid.UUID(fs_uuid).bytes                       # bb_uuid
struct.pack_into(">Q", block, 56, OWNER_INO)                  # bb_owner
struct.pack_into(">I", block, 64, 0)                          # bb_crc (skip)
struct.pack_into(">I", block, 68, 0)                          # bb_pad

# bmbt_rec @ offset 72.  XFS bmbt_rec is two __be64 packed:
#   l0 = (1<<63 if unwritten) | (startoff[0..53] << 9) | (startblock_high[0..8])
#   l1 = (startblock_low[0..20] << 21) | (blockcount[0..20])
# For simplicity: startoff=0, startblock=200, blockcount=10, written
startoff = 0
# data extent: the 10 free blocks right after the BMBT block (same AG),
# as an encoded fsblock (agno << agblklog | agbno)
agblklog = int(os.environ["AGBLKLOG"])
startblock = (int(os.environ["INJECT_AG"]) << agblklog) | (int(os.environ["INJECT_AGBNO"]) + 1)
blockcount = 10
unwritten = 0
l0 = (unwritten << 63) | ((startoff & ((1<<54)-1)) << 9) | ((startblock >> 43) & 0x1FF)
l1 = ((startblock & ((1<<43)-1)) << 21) | (blockcount & ((1<<21)-1))
struct.pack_into(">Q", block, 72, l0)
struct.pack_into(">Q", block, 80, l1)

sys.stdout.buffer.write(bytes(block))
PYEOF

ls -la /tmp/bmbt_block.bin
file /tmp/bmbt_block.bin

# dd 注入
sudo dd if=/tmp/bmbt_block.bin of="$DEV_TINY" bs=4096 seek="$INJECT_FSB" count=1 \
     conv=notrunc 2>&1 | tail -2

# 验证注入成功
sudo xfs_db -r "$DEV_TINY" -c "fsblock $INJECT_FSB" -c "type bmapbtd" -c "p" 2>/dev/null | head -10 | tee -a "$CASE_LOG"

# 跑 xfsrecover -r -J（不强 strict 因为我们要看到注入块）
log "running xfsrecover -r -J..."
( cd "$CASE_OUT" && sudo "$TOOL" -r -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

# V5 leaves name their owner: the orphan leaf must be rebuilt into one
# file for inode 999 (C8, evidence "bmbt") with the extent's content.
log "checking for C8 ino=999..."
result=$(sudo python3 - "$CASE_OUT/RECOVER" "$WANT_SHA" <<'PY'
import sys, json, hashlib, os
o, want = sys.argv[1], sys.argv[2]
for e in json.load(open(o + "/manifest.json")).get("entries", []):
    if e.get("type") == "C8" and e.get("ino") == 999 and "bmbt" in e.get("evidence", ""):
        h = hashlib.sha256(open(os.path.join(o, e["file"]), "rb").read()).hexdigest()
        print("HIT" if h == want else "WRONG-CONTENT")
        break
else:
    print("MISS")
PY
)
log "C8 ino=999 detection: $result"

if [ "$result" != "HIT" ]; then
    log "FAIL: synthesized BMBT block was not recognized + owner-attributed"
    case_done 1; exit 1
fi
log "PASS: orphan BMBT block → file of owner_ino=999 rebuilt byte-exact"
case_done 0
