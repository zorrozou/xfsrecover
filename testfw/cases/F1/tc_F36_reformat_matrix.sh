#!/bin/bash
# TAG: reformat
# tc_F36_reformat_matrix.sh — 重新格式化时新旧文件系统的版本、块大小、AG 数、大小都可能不同。
# mkfs 会清零设备开头 128 KiB 和旧的备份超级块，并覆盖部分 inode，所以不要求 100%，
# 下限来自实测。内容按哈希判定，文件名按 tree/ 下的基本名判定。
set -u
W=${XFSR_BASE:-/tmp}/f36; TOOL=${TOOL:?}
M=$W/m; pass=0; fail=0
sudo umount "$M" 2>/dev/null; sudo rm -rf "$W"; mkdir -p "$M"
LO=; trap 'sudo umount "$M" 2>/dev/null; [ -n "$LO" ] && sudo losetup -d "$LO" 2>/dev/null' EXIT

populate() {
	sudo chown "$(id -u)" "$M"
	python3 - "$M" "$1" <<'PY'
import hashlib, os, random, sys
r, g = sys.argv[1:3]; random.seed(8); o = open(g, "w")
for d in range(30):
    p = f"{r}/dir{d:02d}"; os.mkdir(p)
    for i in range(30):
        n = random.choice((300, 9000, 120000, 700000)); b = random.randbytes(n)
        open(f"{p}/file_{i:03d}.bin", "wb").write(b)
        o.write(f"file_{i:03d}.bin\t{hashlib.sha256(b).hexdigest()}\n")
PY
	sync
}
grade() { # 输出目录 gt → "内容一致数 基本名正确数"
	sudo python3 - "$1" "$2" <<'PY'
import hashlib, os, sys
out, gt = sys.argv[1:3]
want = {}
for l in open(gt):
    n, h = l.split(); want.setdefault(h, set()).add(n)
sha = lambda p: hashlib.sha256(open(p, "rb").read()).hexdigest()
got = set()
for b, _, fs in os.walk(out + "/files"):
    for f in fs:
        got.add(sha(os.path.join(b, f)))
named = set()
for b, _, fs in os.walk(out + "/tree"):
    for f in fs:
        p = os.path.join(b, f)
        if os.path.exists(p):
            h = sha(p)
            if f in want.get(h, ()):
                named.add(h)
print(len(got & set(want)), len(named))
PY
}
one() { # 名字 旧选项 新选项 内容下限 名字下限
	local n=$1 img=$W/$1.img
	truncate -s 2G "$img"; LO=$(sudo losetup -f --show "$img")
	sudo mkfs.xfs -q -f -K $2 "$LO"; sudo mount "$LO" "$M"; populate "$W/$n.gt"; sudo umount "$M"
	sudo mkfs.xfs -q -f -K $3 "$LO"
	sudo "$TOOL" -q -o "$W/o_$n" "$LO" > "$W/o_$n.log" 2>&1; local rc=$?
	sudo losetup -d "$LO"; LO=; rm -f "$img"
	set -- $(grade "$W/o_$n" "$W/$n.gt") "$4" "$5" "$rc"
	if [ "$5" = 0 ] && [ "$1" -ge "$3" ] && [ "$2" -ge "$4" ]; then
		echo "[f36] PASS: $n 内容 $1（下限 $3）名字 $2（下限 $4）"; pass=$((pass+1))
	else
		echo "[f36] FAIL: $n 内容 $1（下限 $3）名字 $2（下限 $4）rc=$5"; fail=$((fail+1))
	fi
}
#   名字          旧                       新                     内容 名字
one v5_v5_same    ""                       ""                     800  800
one v5_v5_ag      "-d agcount=4"           "-d agcount=7"         800  800
one v5_v4         ""                       "-m crc=0"             800  800
one bs1k_bs4k     "-b size=1024"           ""                     700  700
one bs4k_bs1k     ""                       "-b size=1024"         800  800
one bs2k_bs4k     "-b size=2048"           ""                     700  700
one bs1k_bs4k_ag  "-b size=1024 -d agcount=4" "-d agcount=9"      700  700
one big_small     ""                       "-d size=1g"           500  480
one v4_v4_same    "-m crc=0"               "-m crc=0"             600  600
one v4_v4_ag      "-m crc=0 -d agcount=4"  "-m crc=0 -d agcount=7" 600 600
one v4_v5         "-m crc=0"               ""                     600  600
one v4_v5_ag      "-m crc=0 -d agcount=4"  "-d agcount=7"         600  600
one v4i512_v5     "-m crc=0 -i size=512"   ""                     700  700
one v4nof_v5      "-m crc=0 -n ftype=0"    ""                     600  600
one v4bs1k_v5     "-m crc=0 -b size=1024"  ""                     500  500
one v4_v5_size    "-m crc=0"               "-d size=1g"           400  400
one v4_v4_size    "-m crc=0"               "-m crc=0 -d size=1g"  400  400

# 当前就是 V4、没有重格式化：已删除文件仍属于当前文件系统，不能被划到 prev1
truncate -s 2G "$W/own.img"; LO=$(sudo losetup -f --show "$W/own.img")
sudo mkfs.xfs -q -f -K -m crc=0 "$LO"; sudo mount "$LO" "$M"; populate "$W/own.gt"
rm -rf "$M"/dir*; sudo umount "$M"
sudo "$TOOL" -q -o "$W/o_own" "$LO" > "$W/o_own.log" 2>&1
if sudo grep -q '"previous_fs"' "$W/o_own/manifest.json"; then
	echo "[f36] FAIL: V4 上的已删除文件被划到早期文件系统"; fail=$((fail+1))
else
	echo "[f36] PASS: V4 上的已删除文件仍属于当前文件系统"; pass=$((pass+1))
fi
set -- $(grade "$W/o_own" "$W/own.gt")
[ "$1" = 900 ] && { echo "[f36] PASS: V4 删除 900/900"; pass=$((pass+1)); } || { echo "[f36] FAIL: V4 删除 $1/900"; fail=$((fail+1)); }
sudo losetup -d "$LO"; LO=

# 旧 V4 的备份超级块幸存（mkfs 前主超级块已坏，mkfs 不知道旧几何，不清理旧备份），
# 新 V4 文件系统上又有文件被删除：新删除的文件必须按新几何、属于当前文件系统，
# 旧文件属于 prev1。曾经把当前文件系统的已删除 inode 一并划给旧文件系统，按旧几何解码出错误内容。
truncate -s 2G "$W/mix.img"; LO=$(sudo losetup -f --show "$W/mix.img")
sudo mkfs.xfs -q -f -K -m crc=0 -d agcount=4 "$LO"; sudo mount "$LO" "$M"; populate "$W/mix_old.gt"; sudo umount "$M"
sudo dd if=/dev/zero of="$LO" bs=512 count=1 conv=notrunc status=none
sleep 2
sudo mkfs.xfs -q -f -K -m crc=0 -d agcount=7 "$LO"; sudo mount "$LO" "$M"; sudo chown "$(id -u)" "$M"
mkdir "$M/new"; for i in $(seq 1 60); do head -c $((i * 7001)) /dev/urandom > "$M/new/n$i"; done
( cd "$M/new" && sha256sum n* ) > "$W/mix_new.sha"; sync; rm -rf "$M/new"; sudo umount "$M"
sudo "$TOOL" -q -o "$W/o_mix" "$LO" > "$W/o_mix.log" 2>&1
set -- $(sudo python3 - "$W/o_mix" "$W/mix_new.sha" <<'PY'
import hashlib, json, os, sys
out = sys.argv[1]
want = {l.split()[0]: l.split()[1] for l in open(sys.argv[2])}
cur = prev = wrong = 0
for e in json.load(open(out + "/manifest.json"))["entries"]:
    p = os.path.join(out, e["file"])
    if not os.path.isfile(p) or not e["file"].startswith("files/"):
        continue
    h = hashlib.sha256(open(p, "rb").read()).hexdigest()
    if h in want:
        if e.get("previous_fs"): prev += 1
        else: cur += 1
    elif e.get("tree", "").startswith("tree/new/") and e.get("status") != "PARTIAL":
        wrong += 1
print(cur, prev, wrong)
PY
)
[ "$1" = 60 ] && [ "$2" = 0 ] && [ "$3" = 0 ] && { echo "[f36] PASS: 新文件系统的已删除文件 60/60 属于当前文件系统"; pass=$((pass+1)); } \
	|| { echo "[f36] FAIL: 新删除文件 当前 $1 prev $2 错误内容 $3（应为 60 0 0）"; fail=$((fail+1)); }
set -- $(grade "$W/o_mix" "$W/mix_old.gt")
[ "$1" -ge 500 ] && { echo "[f36] PASS: 旧 V4 文件 $1（下限 500）"; pass=$((pass+1)); } || { echo "[f36] FAIL: 旧 V4 文件 $1（下限 500）"; fail=$((fail+1)); }
sudo losetup -d "$LO"; LO=

echo "[f36] $pass passed, $fail failed"
[ "$fail" -eq 0 ] && echo "[f36] PASS" || exit 1
