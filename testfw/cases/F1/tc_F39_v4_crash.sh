#!/bin/bash
# tc_F39_v4_crash.sh — V4 文件系统 rm 后日志已落盘、inode 尚未写回就宕机（xfs_io shutdown）：
# 盘上 inode 看似存活，只有日志里有释放记录。V4 inode 没有 LSN，释放时代数加 1，
# 曾因代数不同而不认这条记录，结果 0 个文件被当作已删除。
set -u
W=${XFSR_BASE:-/tmp}/f39; TOOL=${TOOL:?}; M=$W/m
sudo umount "$M" 2>/dev/null; sudo rm -rf "$W"; mkdir -p "$M"
truncate -s 1G "$W/img"; L=$(sudo losetup -f --show "$W/img")
trap 'sudo umount "$M" 2>/dev/null; sudo losetup -d "$L" 2>/dev/null' EXIT
sudo mkfs.xfs -q -f -m crc=0 "$L" 2>/dev/null || { echo "SKIP: no V4 support"; exit 77; }
sudo mount "$L" "$M" 2>/dev/null || { echo "SKIP: kernel cannot mount V4"; exit 77; }
sudo chmod 777 "$M"; mkdir "$M/t"
for i in $(seq 1 60); do head -c $((i * 5001)) /dev/urandom > "$M/t/f$i"; done
sync; sudo umount "$M"; sudo mount "$L" "$M"   # inode 已写回盘
( cd "$M" && sha256sum t/* ) > "$W/orig.sha"
rm -rf "$M/t"; sudo xfs_io -x -c "shutdown -f" "$M"   # -f：先把日志刷到盘上
sudo umount "$M"
sudo "$TOOL" -q -o "$W/out" "$L" > "$W/run.log" 2>&1
n=$(sudo python3 - "$W/orig.sha" "$W/out" <<'PY'
import hashlib, json, os, sys
w = {l.split()[0]: l.split()[1] for l in open(sys.argv[1])}
got = set(); paths = 0
for e in json.load(open(sys.argv[2] + "/manifest.json"))["entries"]:
    p = os.path.join(sys.argv[2], e["file"])
    if os.path.isfile(p):
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        if h in w and h not in got: got.add(h); paths += e.get("tree") == "tree/" + w[h]
print(len(got), paths)
PY
)
echo "[f39] exact/paths: $n (of 60)"
[ "$n" = "60 60" ] && echo "[f39] PASS" || { echo "[f39] FAIL"; exit 1; }
