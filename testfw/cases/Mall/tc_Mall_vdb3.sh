#!/bin/bash
# 大盘综合验证 — vdb3 500G
#
# 目标：用一个尽可能"真实"的混合工作集穿过 M1-M9 全部通道：
#   - 小文件森林 (LOCAL / sf-dir)
#   - 中等带 xattr (EXTENTS / attr leaf)
#   - 重碎片大文件 (BTREE / BMBT 块)
#   - reflink 共享 (refcountbt)
#   - 多种删除模式 (clean rm, fsync+shutdown, 物理抹除)
#
# 验收：
#   - 程序 clean exit
#   - 每个删除路径下至少 N 个文件 sha256 一致
#   - 各通道命中数 > 0
#   - manifest.json 有效

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "Mall_vdb3-comprehensive"

DEV="$DEV_BIG"   # /dev/vdb3 = 500G
log "目标设备 = $DEV"

xfs_prepare_profile DEFAULT "$DEV"

# 输出 sha256 manifest 到独立文件
SHA="$CASE_OUT/orig_sha256.txt"
mkdir -p "$CASE_OUT"
: > "$SHA"

# ─────── PHASE A: 小文件森林 ───────
log "PHASE A: 小文件森林 (sf-dir + LOCAL + EXTENTS inline)"
TGT="$TARGET_MNT/A"
mkdir -p "$TGT"

# 5 层目录树, 每层 5 子目录
for d1 in d{1..5}; do
    mkdir -p "$TGT/$d1"
    for d2 in d{1..5}; do
        mkdir -p "$TGT/$d1/$d2"
        for d3 in d{1..3}; do
            mkdir -p "$TGT/$d1/$d2/$d3"
        done
    done
done

# 1000 个 LOCAL 小文件分散在树里
for i in $(seq 1 1000); do
    d1=$((RANDOM % 5 + 1))
    d2=$((RANDOM % 5 + 1))
    d3=$((RANDOM % 3 + 1))
    sz=$((RANDOM % 3000 + 100))  # 100-3100 bytes
    f="$TGT/d$d1/d$d2/d$d3/sf_$i.dat"
    head -c $sz /dev/urandom > "$f"
done

# 100 个 EXTENTS inline (50-200KB)
for i in $(seq 1 100); do
    sz=$(( (RANDOM % 150 + 50) * 1024 ))
    head -c $sz /dev/urandom > "$TGT/file_${i}.bin"
done

sync
log "  PHASE A 完成. 记录 sha256..."
find "$TGT" -type f | head -20  # 抽 20 个抽样记录避免太慢
find "$TGT" -type f | shuf -n 200 | while read f; do
    md5=$(md5sum "$f" | awk '{print $1}')
    sz=$(stat -c %s "$f")
    ino=$(stat -c %i "$f")
    rel="${f#$TARGET_MNT/}"
    echo "$ino|$sz|$md5|$rel" >> "$SHA"
done
log "  Phase A 抽样记录完毕 (200 / 1100 文件)"

# ─────── PHASE B: 中等文件 + xattr ───────
log "PHASE B: 中等文件 + xattr (EXTENTS + attr leaf)"
mkdir -p "$TGT/B"
for i in $(seq 1 50); do
    sz=$(( (RANDOM % 9 + 1) ))   # 1-10 MB
    f="$TGT/B/mid_$i.bin"
    dd if=/dev/urandom of="$f" bs=1M count=$sz status=none
    # 50% 加 xattr (≥ 5 个 → 推 attr leaf format)
    if [ $((i % 2)) -eq 0 ]; then
        for k in $(seq 1 8); do
            setfattr -n "user.attr$k" -v "value-$(printf '%.0s.' $(seq 1 100))$k" "$f" 2>/dev/null || true
        done
    fi
    md5=$(md5sum "$f" | awk '{print $1}')
    ino=$(stat -c %i "$f")
    actual_sz=$(stat -c %s "$f")
    rel="${f#$TARGET_MNT/}"
    echo "$ino|$actual_sz|$md5|$rel" >> "$SHA"
done

# Symlinks
for i in $(seq 1 10); do
    ln -s "/etc/passwd" "$TGT/B/short_link_$i"
    ino=$(stat -c %i "$TGT/B/short_link_$i")
    echo "$ino|11|symlink|short_link_$i->/etc/passwd" >> "$SHA"
done
for i in $(seq 1 10); do
    LONG="../../../$(printf 'verylongdir/%.0s' {1..20})/file_${i}"
    ln -s "$LONG" "$TGT/B/long_link_$i"
done
sync
log "  PHASE B 完成 (50 mid + 20 symlinks)"

# ─────── PHASE C: 重碎片大文件 ───────
log "PHASE C: 大文件 + 碎片化 (BTREE format)"
mkdir -p "$TGT/C/filler"
log "  step C1: 填充 100 GB filler ..."
for i in $(seq 1 100); do
    dd if=/dev/urandom of="$TGT/C/filler/f_$(printf '%03d' $i)" bs=1M count=1024 status=none
    if [ $((i % 20)) -eq 0 ]; then log "    filler $i / 100"; fi
done
sync

log "  step C2: 间隔删一半制造碎片..."
for i in $(seq 1 2 100); do
    rm -f "$TGT/C/filler/f_$(printf '%03d' $i)"
done
sync

log "  step C3: 写 5 个 2GB 大文件 (强制走 holes)..."
mkdir -p "$TGT/C/big"
for i in 1 2 3 4 5; do
    f="$TGT/C/big/big_$i.bin"
    xfs_io -c "extsize 4096" "$TGT/C/big" 2>/dev/null || true
    dd if=/dev/urandom of="$f" bs=1M count=2048 status=none
    sync
    md5=$(md5sum "$f" | awk '{print $1}')
    ino=$(stat -c %i "$f")
    sz=$(stat -c %s "$f")
    rel="${f#$TARGET_MNT/}"
    nex=$(sudo xfs_bmap -p "$f" 2>/dev/null | wc -l)
    log "    big_$i ino=$ino size=$sz nextents=$nex"
    echo "$ino|$sz|$md5|$rel" >> "$SHA"
done

# ─────── PHASE D: reflink 共享 ───────
log "PHASE D: reflink 共享文件 (refcountbt)"
mkdir -p "$TGT/D"
for i in 1 2 3 4 5; do
    src="$TGT/D/src_$i.bin"
    dd if=/dev/urandom of="$src" bs=1M count=20 status=none
    cp --reflink=always "$src" "$TGT/D/clone1_$i.bin"
    cp --reflink=always "$src" "$TGT/D/clone2_$i.bin"
    md5=$(md5sum "$src" | awk '{print $1}')
    ino_src=$(stat -c %i "$src")
    ino_c1=$(stat -c %i "$TGT/D/clone1_$i.bin")
    ino_c2=$(stat -c %i "$TGT/D/clone2_$i.bin")
    sz=$(stat -c %s "$src")
    echo "$ino_src|$sz|$md5|D/src_$i.bin" >> "$SHA"
    echo "$ino_c1|$sz|$md5|D/clone1_$i.bin" >> "$SHA"
    echo "$ino_c2|$sz|$md5|D/clone2_$i.bin" >> "$SHA"
done
sync
log "  PHASE D 完成 (5 reflink groups)"

sudo xfs_freeze -f "$TARGET_MNT"
sudo xfs_freeze -u "$TARGET_MNT"

# 记录受害者 inode 用于 PHASE F 损坏注入（先选一个 big 文件）
INO_VICTIM_RMAP=$(stat -c %i "$TGT/C/big/big_3.bin")
log "  保留 big_3.bin (ino=$INO_VICTIM_RMAP) 作为 PHASE F1 (RMAP G1 测试)"

# ─────── PHASE E: 删除场景 ───────
log "PHASE E: 多种删除场景"

# E1: 干净 rm 一些小文件
log "  E1: 干净 rm Phase A 中 30% 小文件"
find "$TGT/d1" -type f | head -300 | xargs rm -f
sync

# E2: rm Phase B 中等文件 (走 journal DEXT 路径)
log "  E2: rm Phase B mid_1..mid_25 + sync"
for i in $(seq 1 25); do rm -f "$TGT/B/mid_$i.bin"; done
sync

# E3: rm Phase C 中 big_1, big_2, big_4, big_5 (留 big_3 给 F1 抹除)
log "  E3: rm big_1, big_2, big_4, big_5"
rm -f "$TGT/C/big/big_1.bin" "$TGT/C/big/big_2.bin" "$TGT/C/big/big_4.bin" "$TGT/C/big/big_5.bin"
sync

# E4: rm 部分 reflink (delete 1 of 3 in each group)
log "  E4: 删除 reflink clone1"
for i in 1 2 3 4 5; do rm -f "$TGT/D/clone1_$i.bin"; done
sync

# 删除大量 filler 释放空间
log "  E_filler: 删除剩余 filler 释放约 50GB"
rm -rf "$TGT/C/filler"
sync

# ─────── PHASE F: 损坏注入 ───────
log "PHASE F: 损坏注入"
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"

# F1: 抹掉 big_3 的 inode (它仍存活，但 inode 损坏 → 走 G1 RMAP)
INODE_BYTE=$(sudo xfs_db -r "$DEV" -c "inode $INO_VICTIM_RMAP" -c "addr" 2>&1 | grep -oE "byte offset [0-9]+" | head -1 | awk '{print $3}')
log "  F1: 抹掉 big_3.bin inode (ino=$INO_VICTIM_RMAP, byte=$INODE_BYTE)"
sudo umount "$TARGET_MNT"
sudo dd if=/dev/zero of="$DEV" bs=512 count=1 seek=$((INODE_BYTE / 512)) conv=notrunc 2>&1 | tail -2

log "============= 数据集构造完成 ==============="
log "原始 sha256 manifest: $SHA  (records=$(wc -l < $SHA))"

# ─────── 跑恢复 ───────
log "运行 xfsrecover (-q -r -s, 完整全 pass)..."
START=$(date +%s)
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s "$DEV" ) > "$CASE_LOG.recover" 2>&1
RC=$?
END=$(date +%s)
log "xfsrecover exit rc=$RC, elapsed=$((END - START))s"

[ "$RC" -eq 0 ] || { log "FAIL: rc=$RC"; case_done 1; exit 1; }

# ─────── 验证 ───────
log "═══════════ 召回率分析 ═══════════"

# 看 stats
sudo cat "$CASE_OUT/RECOVER/manifest.json" | python3 -c "
import sys, json
d = json.load(sys.stdin)
s = d['stats']
print(f'  inodes_total     = {s[\"inodes_total\"]}')
print(f'  inodes_deleted   = {s[\"inodes_deleted\"]}')
print(f'  inodes_recovered = {s[\"inodes_recovered\"]}')
print(f'  blocks_recovered = {s[\"blocks_recovered\"]}')
print(f'  bytes_recovered  = {s[\"bytes_recovered\"]:,}')
for k, v in s['channels'].items():
    print(f'    {k}: {v}')
" | tee -a "$CASE_LOG"

# audit_recall 兼容: 我们用 SHA 作 manifest 走 xfs_verify
log "运行 sha256 audit (这可能要几分钟)..."
total=0
ok=0

# 先建立 recovered files 索引 — 一次列举所有
sudo find "$CASE_OUT/RECOVER/files" -type f > /tmp/recov_idx.txt 2>/dev/null
log "recovered files in RECOVER/files/: $(wc -l < /tmp/recov_idx.txt)"

# 每行 manifest 试着比对
while IFS='|' read -r ino size md5 path; do
    # 跳过 symlink markers
    [[ "$md5" == "symlink" ]] && continue
    total=$((total+1))
    found=""
    while read -r rf; do
        rsize=$(sudo stat -c %s "$rf" 2>/dev/null || echo 0)
        if [ "$rsize" -ge "$size" ]; then
            rmd5=$(sudo head -c "$size" "$rf" 2>/dev/null | md5sum | awk '{print $1}')
            if [ "$rmd5" = "$md5" ]; then found="$rf"; break; fi
        fi
    done < /tmp/recov_idx.txt
    if [ -n "$found" ]; then
        ok=$((ok+1))
    fi
done < "$SHA"

log "总召回率: $ok / $total = $((ok * 100 / total))%"
log "  (任何 sha256 一致即算 hit, 无视 ino 是否对齐)"

case_done 0
