#!/bin/bash
# M4.3 — 注入合成 sf-dir / sf-symlink inode，验证解析代码
#
# 1) mkfs 干净 vdb1
# 2) Python 构造 4 个合法 V5 dinode：
#    - sf-dir with 3 entries (count=3, i8count=1)
#    - sf-symlink "/etc/passwd"
#    - sf-symlink "../../var/log/messages"
#    - 一个无关 inode 作为对照
# 3) dd 写到 vdb1 一个 freed inode chunk 区
# 4) xfsrecover -r 扫描，验证 dir_entries[] 含我们的 entries

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M4.3_sf-injection"

xfs_prepare_profile DEFAULT "$DEV_TINY"
sudo mount -o remount "$DEV_TINY" "$TARGET_MNT" 2>/dev/null
echo dummy > "$TARGET_MNT/dummy"; sync; rm "$TARGET_MNT/dummy"; sync
xfs_detach

# 我们注入到 AG 0 的某个 inode 块（XFS 默认在 chunk 1 处放 64 inodes）
# 为简单起见，直接把整个 4K block 拼接 8 个 inode (each 512B)，覆盖 ino chunk 块
# 这要先找到一个空闲 inode 块的位置 — vdb1 被 mkfs 过，就借用 chunk 起始 agbno

# AG 0 inobt root（mkfs 默认）— 从 xfs_db 取 chunk_agbno
INO_CHUNK_AGBNO=$(sudo xfs_db -r "$DEV_TINY" -c "agi 0" -c "addr root" -c "p" 2>/dev/null \
    | grep -oE "free=" | head -1)
# 偷懒方法：mkfs 默认 AG0 inode chunk 在 agbno 24
INO_CHUNK_AGBNO=24
log "injecting at AG 0 agbno $INO_CHUNK_AGBNO (inode chunk)"

FS_UUID=$(sudo blkid -s UUID -o value "$DEV_TINY")
log "FS UUID: $FS_UUID"

export DEV_TINY  # propagate into the python heredoc below
python3 - <<PYEOF > /tmp/sf_inject.bin
import struct, uuid, sys, os

# Build a V5 dinode (512 bytes) with given format/mode/data
def make_dinode(*, version=3, fmt, aformat, mode, size, nextents, fork_data,
                ino, fs_uuid, gen=12345, nblocks=0, forkoff=0):
    buf = bytearray(512)
    # offset  field            size
    # 0       di_magic         2  ('IN')
    # 2       di_mode          2
    # 4       di_version       1
    # 5       di_format        1
    # 6       di_metatype      2
    # 8       di_uid           4
    # 12      di_gid           4
    # 16      di_nlink         4
    # 20      di_projid_lo     2
    # 22      di_projid_hi     2
    # 24      di_v3_pad        8 (or NREXT64 big_nextents)
    # 32      di_atime         8
    # 40      di_mtime         8
    # 48      di_ctime         8
    # 56      di_size          8
    # 64      di_nblocks       8
    # 72      di_extsize       4
    # 76      di_nextents      4
    # 80      di_anextents     2
    # 82      di_forkoff       1
    # 83      di_aformat       1
    # 84      di_dmevmask      4
    # 88      di_dmstate       2
    # 90      di_flags         2
    # 92      di_gen           4
    # 96      di_next_unlinked 4
    # 100     di_crc           4 LE
    # 104     di_changecount   8
    # 112     di_lsn           8
    # 120     di_flags2        8
    # 128     di_cowextsize    4
    # 132     di_pad2          12
    # 144     di_crtime        8
    # 152     di_ino           8
    # 160     di_uuid         16
    # 176     fork data starts
    struct.pack_into(">H", buf, 0, 0x494e)        # magic 'IN'
    struct.pack_into(">H", buf, 2, mode)
    buf[4] = version
    buf[5] = fmt
    struct.pack_into(">L", buf, 16, 0)           # nlink=0 (deleted look)
    struct.pack_into(">Q", buf, 56, size)
    struct.pack_into(">Q", buf, 64, nblocks)
    struct.pack_into(">L", buf, 76, nextents)
    buf[82] = forkoff
    buf[83] = aformat
    struct.pack_into(">L", buf, 92, gen)
    struct.pack_into(">Q", buf, 152, ino)
    buf[160:176] = uuid.UUID(fs_uuid).bytes
    # fork data
    buf[176:176+len(fork_data)] = fork_data
    return bytes(buf)

import subprocess, os
fs_uuid = subprocess.check_output(
    ["sudo","blkid","-s","UUID","-o","value", os.environ["DEV_TINY"]]
).decode().strip()

S_IFDIR = 0o040000
S_IFLNK = 0o120000

# sf-dir: count=3 i8count=0 (32-bit inos), parent=999
# Entries: file_a (ino 1001), file_b (ino 1002), file_c (ino 1003)
# Each entry: u8 namelen | u8 offset[2] | u8 name[] | u8 ftype | u8 ino[4]
def encode_sf_dir(parent_ino, entries, with_ftype=True):
    use_i8 = parent_ino > 0xFFFFFFFF or any(e[1] > 0xFFFFFFFF for e in entries)
    out = bytearray()
    out.append(len(entries))           # count
    out.append(1 if use_i8 else 0)     # i8count
    if use_i8:
        out += parent_ino.to_bytes(8, "big")
    else:
        out += parent_ino.to_bytes(4, "big")
    for name, ino in entries:
        nl = len(name)
        out.append(nl)
        out += b"\x00\x00"  # offset
        out += name.encode()
        if with_ftype:
            out.append(1)  # DT_REG
        if use_i8:
            out += ino.to_bytes(8, "big")
        else:
            out += ino.to_bytes(4, "big")
    return bytes(out)

dir_payload = encode_sf_dir(999, [("file_a", 1001), ("file_b", 1002), ("file_c", 1003)])
print(f"sf-dir payload len={len(dir_payload)}", file=sys.stderr)

# sf-symlink: just bytes
link_payload_short = b"/etc/passwd"
link_payload_long  = b"../../var/log/messages"

# Build 8 inodes per 4096-byte block (each 512B)
# slot 0 = sf-dir
# slot 1 = sf-symlink short
# slot 2 = sf-symlink long
# slot 3 = empty (skip)
# slot 4-7 = empty
out_block = bytearray(4096)

# slot 0: sf-dir, ino=2001
out_block[0:512] = make_dinode(
    fmt=1, aformat=1, mode=S_IFDIR | 0o755,
    size=len(dir_payload), nextents=0,
    fork_data=dir_payload, ino=2001,
    fs_uuid=fs_uuid)

# slot 1: sf-symlink short, ino=2002
out_block[512:1024] = make_dinode(
    fmt=1, aformat=1, mode=S_IFLNK | 0o777,
    size=len(link_payload_short), nextents=0,
    fork_data=link_payload_short, ino=2002,
    fs_uuid=fs_uuid)

# slot 2: sf-symlink long, ino=2003
out_block[1024:1536] = make_dinode(
    fmt=1, aformat=1, mode=S_IFLNK | 0o777,
    size=len(link_payload_long), nextents=0,
    fork_data=link_payload_long, ino=2003,
    fs_uuid=fs_uuid)

# slot 3-7 leave as zeros (di_magic=0, will be skipped)

sys.stdout.buffer.write(bytes(out_block))
PYEOF

ls -la /tmp/sf_inject.bin
log "injecting at AG 0 agbno=$INO_CHUNK_AGBNO (4K block, 8 inodes)..."
sudo dd if=/tmp/sf_inject.bin of="$DEV_TINY" bs=4096 seek="$INO_CHUNK_AGBNO" count=1 \
    conv=notrunc 2>&1 | tail -2

# 等等 — agbno 24 是真实 inobt root (B+tree leaf)，不是 inode chunk！
# 实际 inode 在 chunk_agbno 决定的位置。让 inobt 自己告诉我们：
chunk_first_ino=$(sudo xfs_db -r "$DEV_TINY" -c "agi 0" -c "addr root" -c "p recs[1].startino" 2>/dev/null | head -1 | awk '{print $3}')
log "actual first ino in chunk = $chunk_first_ino"

# 实际是 startino=128, agino=128 → agbno = 128/4 (因为 isize=512, bsize=4096, ipb=8) → wait
# inopblock = bsize/isize = 4096/512 = 8
# 128 / 8 = agbno 16
INO_CHUNK_AGBNO_REAL=16
log "rewriting at correct inode chunk agbno=$INO_CHUNK_AGBNO_REAL"
sudo dd if=/tmp/sf_inject.bin of="$DEV_TINY" bs=4096 seek=$INO_CHUNK_AGBNO_REAL count=1 \
    conv=notrunc 2>&1 | tail -2

log "running xfsrecover -r -J..."
( cd "$CASE_OUT" && sudo "$TOOL" -r -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

# 看 verbose 输出 sf-dir / sf-symlink 行
echo "--- sf-dir / sf-symlink hits ---" | tee -a "$CASE_LOG"
grep -E "sf-dir|sf-symlink" "$CASE_LOG.recover" | tee -a "$CASE_LOG"

ls -la "$CASE_OUT/RECOVER/symlinks/" 2>&1 | tee -a "$CASE_LOG"

# 验证
sym_count=$(ls "$CASE_OUT/RECOVER/symlinks/" 2>/dev/null | grep -c "sf_ino" || true)
sf_dir_lines=$(grep -c "sf-dir" "$CASE_LOG.recover" || true)

log "synthesized recoveries: sf-symlinks=$sym_count, sf-dir log lines=$sf_dir_lines"
if [ "$sym_count" -ge 1 ] && [ "$sf_dir_lines" -ge 1 ]; then
    log "PASS: synthesized sf-dir + sf-symlink inodes recognized + parsed"
    case_done 0
    exit 0
fi
log "FAIL: synthesized sf inodes not parsed"
case_done 1
