#!/bin/bash
# TC6+7: C6 file carving + C7 symlink/xattr injection test
set -u

WORK=${WORK:-/mnt/work}
TARGET_MNT=${TARGET_MNT:-/mnt/target}
LOG_DIR=${LOG_DIR:-$WORK/logs}
RECOVER_BASE=${RECOVER_BASE:-$WORK/recover_out}
TOOL=${TOOL:-$WORK/xfs_recover/db/xfsrecover}
DEV=/dev/vdb1

die() { echo "[FATAL] $*" >&2; exit 1; }
log() { echo "[$(date +%H:%M:%S)] $*"; }

TS=$(date +%Y%m%d_%H%M%S)
TEST_LOG="$LOG_DIR/tc67_${TS}.log"
OUTDIR="$RECOVER_BASE/tc67_${TS}"

exec > >(tee "$TEST_LOG") 2>&1
log "========== TC6+7: Carve + Symlink/Xattr injection test =========="

sudo umount "$DEV" 2>/dev/null || sudo umount -l "$DEV" 2>/dev/null || true
sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 1

# ─── Setup ───
sudo mkfs.xfs -f -m crc=1 "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$TARGET_MNT"
sudo chown ubuntu:ubuntu "$TARGET_MNT"

# Create a small file so BNO tree is initialized, then delete it
dd if=/dev/urandom of="$TARGET_MNT/dummy" bs=1K count=1 2>/dev/null
sync; sudo rm -f "$TARGET_MNT/dummy"; sync
sudo umount "$TARGET_MNT"

# ─── Determine safe injection FSB ───
# Use AG 1 at a high agbno that is far past metadata and guaranteed free.
AG_BLOCKS=$(sudo xfs_db -r -c "sb 0" -c "p agblocks" "$DEV" 2>/dev/null | head -1 | grep -o '[0-9]\+')
AG_BLOCKS=${AG_BLOCKS:-655360}
INJECT_BASE=$((AG_BLOCKS + 10000))  # AG 1, agbno 10000 — well past AG metadata
log "Injection base FSB: $INJECT_BASE (AG 1, agbno 10000)"

# ─── Create synthetic blocks ───
log "=== Creating synthetic test blocks ==="
sudo rm -f /tmp/block_pdf.bin /tmp/block_png.bin /tmp/block_symlink.bin /tmp/block_attr_leaf.bin /tmp/block_attr_rmt.bin

# C6: PDF signature block
python3 <<'PYEOF' > /tmp/block_pdf.bin
import sys
data = b'%PDF-1.4\n%\xe2\xe3\xcf\xd3\n'
data += b'1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n'
data += b'x' * (4096 - len(data))
sys.stdout.buffer.write(data)
PYEOF

# C6: PNG signature block
python3 <<'PYEOF' > /tmp/block_png.bin
import sys
data = b'\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0dIHDR'
data += b'\x00\x00\x00\x01\x00\x00\x00\x01\x08\x02\x00\x00\x00\x90wS\xde'
data += b'\x00\x00\x00\x0cIDAT\x78\x9cc\xf8\xcf\xc0\x00\x00\x01\x01\x00\x05\x18\xd8N'
tail = b'\x00\x00\x00\x00IEND\xaeB' + bytes([96]) + b'\x82'
data += tail
data += b'\x00' * (4096 - len(data))
sys.stdout.buffer.write(data)
PYEOF

# C7: Symlink block (XFS_SYMLINK_MAGIC = 0x58534c4d)
# Must match struct xfs_dsymlink_hdr layout exactly:
#   sl_magic(4) + sl_offset(4) + sl_bytes(4) + sl_crc(4)
#   + sl_uuid(16) + sl_owner(8) + sl_blkno(8) + sl_lsn(8) = 56 bytes
python3 <<'PYEOF' > /tmp/block_symlink.bin
import sys, struct
target = b'/var/log/syslog'
hdr  = struct.pack('>I', 0x58534c4d)   # sl_magic  offset 0
hdr += struct.pack('>I', 0)            # sl_offset offset 4
hdr += struct.pack('>I', len(target))  # sl_bytes  offset 8
hdr += struct.pack('>I', 0)            # sl_crc    offset 12
hdr += b'\x00' * 16                    # sl_uuid   offset 16
hdr += struct.pack('>Q', 0)            # sl_owner  offset 32
hdr += struct.pack('>Q', 0)            # sl_blkno  offset 40
hdr += struct.pack('>Q', 0)            # sl_lsn    offset 48
data = hdr + target
data += b'\x00' * (4096 - len(data))
sys.stdout.buffer.write(data)
PYEOF

# C7: Xattr leaf block (XFS_ATTR3_LEAF_MAGIC = 0x3bee at offset 8)
# Must match struct xfs_attr3_leaf_hdr layout
python3 <<'PYEOF' > /tmp/block_attr_leaf.bin
import sys, struct
bsize = 4096
# struct xfs_da3_blkinfo (56 bytes) at offset 0 — includes __be64 owner at offset 48
hdr  = struct.pack('>I', 0)            # forw       offset 0
hdr += struct.pack('>I', 0)            # back       offset 4
hdr += struct.pack('>H', 0x3bee)       # magic      offset 8  (XFS_ATTR3_LEAF_MAGIC)
hdr += struct.pack('>H', 0)            # pad        offset 10
hdr += struct.pack('>I', 0)            # crc        offset 12
hdr += struct.pack('>Q', 0)            # blkno      offset 16
hdr += struct.pack('>Q', 0)            # lsn        offset 24
hdr += b'\x00' * 16                    # uuid       offset 32
hdr += struct.pack('>Q', 0)            # owner      offset 48
# struct xfs_attr3_leaf_hdr continues at offset 56 (total header = 80 bytes)
hdr += struct.pack('>H', 1)            # count      offset 56
hdr += struct.pack('>H', 5)            # usedbytes  offset 58
hdr += struct.pack('>H', 4091)         # firstused  offset 60
hdr += struct.pack('B', 0)             # holes      offset 62
hdr += struct.pack('B', 0)             # pad1       offset 63
hdr += b'\x00' * 12                    # freemap[3] offset 64
hdr += struct.pack('>I', 0)            # pad2       offset 76
# Total header: 80 bytes

# xfs_attr_leaf_entry at offset 80
entry  = struct.pack('>I', 0)          # hashval
entry += struct.pack('>H', 4091)       # nameidx -> local entry at block end
entry += struct.pack('B', 1)           # flags = XFS_ATTR_LOCAL
entry += struct.pack('B', 0)           # pad2
# Total entry: 8 bytes

# xfs_attr_leaf_name_local at offset 4091 (growing from bottom)
local  = struct.pack('>H', 1)          # valuelen = 1
local += struct.pack('B', 1)           # namelen = 1
local += b'a'                           # name = "a"
local += b'b'                           # value = "b"
# Total local: 5 bytes

# Fill middle with zeros
middle = b'\x00' * (4091 - 88)         # 88 = 80 (hdr) + 8 (entry)
data = hdr + entry + middle + local
assert len(data) == bsize
sys.stdout.buffer.write(data)
PYEOF

# C7: Remote xattr value block (XFS_ATTR3_RMT_MAGIC = 0x5841524d)
# struct xfs_attr3_rmt_hdr = 56 bytes
python3 <<'PYEOF' > /tmp/block_attr_rmt.bin
import sys, struct
val = b'HELLO REMOTE XATTR VALUE! This is recovered remote xattr data.\n'
hdr  = struct.pack('>I', 0x5841524d)   # rm_magic  offset 0
hdr += struct.pack('>I', 0)            # rm_offset offset 4
hdr += struct.pack('>I', len(val))     # rm_bytes  offset 8
hdr += struct.pack('>I', 0)            # rm_crc    offset 12
hdr += b'\x00' * 16                    # rm_uuid   offset 16
hdr += struct.pack('>Q', 0)            # rm_owner  offset 32
hdr += struct.pack('>Q', 0)            # rm_blkno  offset 40
hdr += struct.pack('>Q', 0)            # rm_lsn    offset 48
data = hdr + val
data += b'\x00' * (4096 - len(data))
sys.stdout.buffer.write(data)
PYEOF

# Verify blocks
log "Created: PDF=$(wc -c < /tmp/block_pdf.bin) PNG=$(wc -c < /tmp/block_png.bin) SYMLINK=$(wc -c < /tmp/block_symlink.bin) ATTR_LEAF=$(wc -c < /tmp/block_attr_leaf.bin) ATTR_RMT=$(wc -c < /tmp/block_attr_rmt.bin)"
xxd -l 32 /tmp/block_pdf.bin
xxd -l 32 /tmp/block_symlink.bin
xxd -l 80 /tmp/block_attr_leaf.bin | head -3
xxd -l 32 /tmp/block_attr_rmt.bin

# ─── Inject blocks into free space at known-free FSBs ───
log "=== Injecting blocks at FSB=$INJECT_BASE onwards ==="

sudo dd if=/tmp/block_pdf.bin       of="$DEV" bs=4096 seek="$INJECT_BASE"       count=1 conv=notrunc 2>/dev/null
sudo dd if=/tmp/block_png.bin       of="$DEV" bs=4096 seek=$((INJECT_BASE + 1)) count=1 conv=notrunc 2>/dev/null
sudo dd if=/tmp/block_symlink.bin   of="$DEV" bs=4096 seek=$((INJECT_BASE + 2)) count=1 conv=notrunc 2>/dev/null
sudo dd if=/tmp/block_attr_leaf.bin of="$DEV" bs=4096 seek=$((INJECT_BASE + 3)) count=1 conv=notrunc 2>/dev/null
sudo dd if=/tmp/block_attr_rmt.bin  of="$DEV" bs=4096 seek=$((INJECT_BASE + 4)) count=1 conv=notrunc 2>/dev/null
sync

# Verify injection
log "Verifying injection at FSB=$INJECT_BASE (PDF):"
sudo dd if="$DEV" bs=4096 skip="$INJECT_BASE" count=1 2>/dev/null | xxd -l 32
log "Verifying injection at FSB=$((INJECT_BASE + 2)) (Symlink):"
sudo dd if="$DEV" bs=4096 skip=$((INJECT_BASE + 2)) count=1 2>/dev/null | xxd -l 32
log "Verifying injection at FSB=$((INJECT_BASE + 3)) (AttrLeaf):"
sudo dd if="$DEV" bs=4096 skip=$((INJECT_BASE + 3)) count=1 2>/dev/null | xxd -l 80 | head -3
log "Verifying injection at FSB=$((INJECT_BASE + 4)) (AttrRemote):"
sudo dd if="$DEV" bs=4096 skip=$((INJECT_BASE + 4)) count=1 2>/dev/null | xxd -l 32

# ─── Run recovery ───
log "=== Running recovery ==="
mkdir -p "$OUTDIR"
(cd "$OUTDIR" && timeout 180 sudo "$TOOL" "$DEV" 2>&1)

# Check final stats
log ""
log "=== Recovery summary ==="
grep -A15 "Recovery complete" "$TEST_LOG" | tail -16

# ─── Verify C6 output ───
RDIR="$OUTDIR/RECOVER"
log ""
log "=== C6: Carved files ==="
find "$RDIR/files" -name "carve_*" 2>/dev/null | while read f; do
    sz=$(stat -c %s "$f" 2>/dev/null)
    firstbytes=$(xxd -l 16 "$f" 2>/dev/null | head -1)
    log "  $(basename $f) size=$sz  $firstbytes"
done

# ─── Verify C7 output ───
log ""
log "=== C7: Symlink files ==="
find "$RDIR/symlinks" -type f 2>/dev/null | while read f; do
    log "  $(basename $f): $(cat $f 2>/dev/null)"
done

log ""
log "=== C7: Xattr files ==="
find "$RDIR/xattr" -type f 2>/dev/null | while read f; do
    log "  $(basename $f):"
    cat "$f" 2>/dev/null
done

log "TC6+7 DONE"
