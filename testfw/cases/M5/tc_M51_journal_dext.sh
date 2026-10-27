#!/bin/bash
# M5.1 — fsync → rm → 立即强制 umount → journal 含 inode core + extent
#
# 这是 M5 的核心目标：从 journal 恢复出**已删除文件**的 inode core 和
# extent map，做出来后能成功恢复至少 1 个 sha256 一致的删除文件。
#
# 关键序列：
# 1. write file + fsync (data 落盘 + inode 落盘 + journal commit)
# 2. rm file (生成 ifree transaction，但 journal 还没 checkpoint)
# 3. xfs_io shutdown -f → 阻止 inode buffer writeback (清空 inode 字段)
# 4. umount -l (不触发 sync)
# 5. xfsrecover 应能从 journal DEXT 取回原 extent，恢复出 sha256 一致的文件

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M5.1_journal-dext"

# 先把 dirty writeback 拖远，避免 inode buffer 自动刷
OLD_WB=$(cat /proc/sys/vm/dirty_writeback_centisecs)
OLD_EX=$(cat /proc/sys/vm/dirty_expire_centisecs)
sudo sh -c 'echo 720000 > /proc/sys/vm/dirty_writeback_centisecs' || true
sudo sh -c 'echo 720000 > /proc/sys/vm/dirty_expire_centisecs' || true
trap "sudo sh -c \"echo $OLD_WB > /proc/sys/vm/dirty_writeback_centisecs\"; sudo sh -c \"echo $OLD_EX > /proc/sys/vm/dirty_expire_centisecs\"" EXIT

xfs_prepare_profile DEFAULT "$DEV_TINY"

# 写一个 4MB 文件，fsync 让 inode + data 进 journal
TGT="$TARGET_MNT/m51"
mkdir -p "$TGT"
dd if=/dev/urandom of="$TGT/victim.bin" bs=1M count=4 status=none conv=fsync
sync
INO=$(stat -c %i "$TGT/victim.bin")
ORIG_MD5=$(md5sum "$TGT/victim.bin" | awk '{print $1}')
ORIG_SIZE=$(stat -c %s "$TGT/victim.bin")
log "victim ino=$INO size=$ORIG_SIZE md5=$ORIG_MD5"

# 验证 inode 此时确实有完整 metadata
sudo xfs_freeze -f "$TARGET_MNT"; sudo xfs_freeze -u "$TARGET_MNT"
sudo xfs_db -r "$DEV_TINY" -c "inode $INO" -c "p core" 2>/dev/null \
    | grep -E "magic|mode|format|size|nextents|nlinkv2" \
    | tee -a "$CASE_LOG"

# 关键：delete + 立即 shutdown，让 journal 留下 ifree transaction，
#       但 inode buffer 不写盘
log "rm + shutdown -f"
rm -f "$TGT/victim.bin"
# 不 sync —— 让 ifree transaction 还在 journal
sudo xfs_io -x -c "shutdown -f" "$TARGET_MNT" 2>/dev/null || true

# 强制 umount
sudo umount -f "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
sleep 2

log "post-shutdown inode state:"
sudo xfs_db -r "$DEV_TINY" -c "inode $INO" -c "p core" 2>/dev/null \
    | grep -E "core\\.(magic|mode|format|size|nextents|nlinkv2)" \
    | tee -a "$CASE_LOG"

# 跑 xfsrecover —— 注意这次 NOT 加 -J，要走 journal 路径
log "running xfsrecover -q -r -s (with journal)..."
( cd "$CASE_OUT" && sudo "$TOOL" -q -r -s "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1
rc=$?
log "exit rc=$rc"
[ "$rc" -eq 0 ] || { log "FAIL: xfsrecover crashed"; case_done 1; exit 1; }

# 看 stats
sudo cat "$CASE_OUT/RECOVER/manifest.json" | python3 -c "
import sys, json
d = json.load(sys.stdin)
s = d['stats']
print(f'  total={s[\"inodes_total\"]} deleted={s[\"inodes_deleted\"]} '
      f'high={s[\"inodes_high_conf\"]} recovered={s[\"inodes_recovered\"]} '
      f'C1={s[\"channels\"][\"C1_inode\"]} C4={s[\"channels\"][\"C4_journal\"]}')
" | tee -a "$CASE_LOG"

# 看 manifest 中 ino == INO 的文件
log "looking for files matching ino=$INO..."
INO_VAR="$INO" python3 -c "
import os, json
ino = int(os.environ['INO_VAR'])
d = json.load(open('$CASE_OUT/RECOVER/manifest.json'.replace('\$', '')))
hits = [e for e in d.get('entries',[]) if e.get('ino')==ino]
for e in hits:
    print(f'  matched: type={e[\"type\"]} file={e[\"file\"]} size={e[\"size\"]}')
print(f'  total matching ino=$INO_VAR : {len(hits)}')
" 2>&1 | tee -a "$CASE_LOG"

# 在 RECOVER/files/ 中查找内容匹配的文件
log "searching for MD5 match (any channel; C4-specific checks are in M9)..."
match=0
for f in $(sudo find "$CASE_OUT/RECOVER/files" -type f 2>/dev/null); do
    rsize=$(sudo stat -c %s "$f" 2>/dev/null || echo 0)
    if [ "$rsize" -ge "$ORIG_SIZE" ]; then
        rmd5=$(sudo head -c "$ORIG_SIZE" "$f" | md5sum | awk '{print $1}')
        if [ "$rmd5" = "$ORIG_MD5" ]; then
            log "  MATCH: $f"
            match=1
            break
        fi
    fi
done

if [ "$match" -eq 1 ]; then
    log "PASS: a recovery channel produced MD5-matching content (does not prove C4)"
    case_done 0
else
    log "FAIL: no recovered file matches original md5"
    log "  (M5 journal DEXT decode may not have been triggered)"
    case_done 1
    exit 1
fi
