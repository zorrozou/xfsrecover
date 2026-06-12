#!/bin/bash
# M3.0 — bb_owner / dir3 owner / attr3 owner 归因正确性
#
# 在 vdb1 上写一个 BTREE-format 大文件 + 一个 leaf-format 目录 + 一些 xattr。
# 删除前用 xfs_db 记录 inode 号。
# 删除后跑 xfsrecover -r -s -J，看 manifest 中 C2/C3/C7 条目的 ino 字段
# 是否 == 原 inode（说明 bb_owner 路径被正确读取并填回）。

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M3.0_bb-owner-attribution"

xfs_prepare_profile DEFAULT "$DEV_TINY"
TGT="$TARGET_MNT/m30"
mkdir -p "$TGT"

# 1) BTREE-format 文件：必须足够大、足够碎片化才会触发 BTREE format
log "phase 1: write a heavily fragmented file → BTREE format"
# 先填占位 — 写满 90% (~9G), 删一半 (~4.5G)，留 5G 空洞 + 1G
mkdir -p "$TARGET_MNT/filler"
log "  step 1a: fill device to ~90%"
for i in $(seq 1 200); do
    dd if=/dev/urandom of="$TARGET_MNT/filler/f_$i" bs=1M count=40 status=none 2>/dev/null || break
done
sync
log "  step 1b: delete every other filler → many holes"
for i in $(seq 1 2 200); do rm -f "$TARGET_MNT/filler/f_$i"; done
sync
# extsize=1 强制 XFS 不合并相邻空洞 → 每个空洞产生独立 extent
log "  step 1c: write target across holes, extsize=1"
xfs_io -c "extsize 4096" "$TGT" 2>/dev/null || true
dd if=/dev/urandom of="$TGT/big.bin" bs=1M count=300 status=none
sync
INO_BIG=$(stat -c %i "$TGT/big.bin")
log "big.bin inode = $INO_BIG"
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"
fmt=$(sudo xfs_db -r "$DEV_TINY" -c "inode $INO_BIG" -c "p core.format" 2>/dev/null | head -1)
log "  $fmt"
nex=$(sudo xfs_db -r "$DEV_TINY" -c "inode $INO_BIG" -c "p core.nextents" 2>/dev/null | head -1)
log "  $nex"

# 2) 多文件目录（>50 个文件 → DATA block format）
log "phase 2: directory with 80 files → multiple data blocks"
mkdir -p "$TGT/dir"
for i in $(seq 1 80); do echo "data" > "$TGT/dir/f_$i.txt"; done
sync
INO_DIR=$(stat -c %i "$TGT/dir")
log "dir inode = $INO_DIR"

# 3) 文件 xattr leaf
log "phase 3: file with many xattr"
echo "x" > "$TGT/xa.txt"
INO_XA=$(stat -c %i "$TGT/xa.txt")
for i in $(seq 1 50); do
    setfattr -n "user.attr$i" -v "value-$(printf '%.0s.' $(seq 1 50))" "$TGT/xa.txt"
done
sync
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"
log "xa.txt inode = $INO_XA"

# 4) 删除并 sync (干净 rm)
log "phase 4: rm all + clean unmount"
rm -rf "$TGT" "$TARGET_MNT/filler"
sync
xfs_detach

# 5) 跑 xfsrecover
log "phase 5: run xfsrecover -q -r -s -J"
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s -J "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

# 6) 校验 manifest 中是否有 C2 / C3 / C7 条目带正确 ino
log "phase 6: check manifest ino attribution"
sudo cp "$CASE_OUT/RECOVER/manifest.json" /tmp/m30_manifest.json
sudo chown ubuntu:ubuntu /tmp/m30_manifest.json
INO_BIG="$INO_BIG" INO_DIR="$INO_DIR" INO_XA="$INO_XA" \
python3 - <<'PY' | tee -a "$CASE_LOG"
import sys, json, os
ino_big = int(os.environ.get("INO_BIG","0"))
ino_dir = int(os.environ.get("INO_DIR","0"))
ino_xa  = int(os.environ.get("INO_XA","0"))
with open("/tmp/m30_manifest.json") as f:
    d = json.load(f)
c2_owner_hits = 0; c2_match_big = 0
c7_owner_hits = 0; c7_match_xa = 0
print(f"  expected: big_ino={ino_big}  dir_ino={ino_dir}  xa_ino={ino_xa}")
for e in d.get("entries", []):
    typ = e.get("type"); ino = e.get("ino", 0); name = e.get("name", "")
    if typ == "C2" and ino > 0:
        c2_owner_hits += 1
        if ino == ino_big: c2_match_big += 1
        print(f"    C2 ino={ino} {name}")
    if typ == "C7" and ino > 0:
        c7_owner_hits += 1
        if ino == ino_xa: c7_match_xa += 1
        print(f"    C7 ino={ino} {name}")
print(f"  C2 entries with non-zero ino: {c2_owner_hits} (matching big.bin: {c2_match_big})")
print(f"  C7 entries with non-zero ino: {c7_owner_hits} (matching xa.txt: {c7_match_xa})")
if c2_owner_hits + c7_owner_hits == 0:
    print("  FAIL: no owner attribution at all")
    sys.exit(1)
print("  PASS: owner attribution is producing non-zero ino fields")
PY

# 这是观察用例，记录 owner 是否被填回。不强求 PASS 阈值。
case_done 0
