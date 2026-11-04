#!/bin/bash
# TAG: reformat
# tc_F37_other_signatures.sh — XFS 被 wipefs、mkswap、LUKS、NTFS 覆盖，或开头被大段写入，
# 或磁盘被重新分区并在新分区上建 ext4。备份超级块仍在时应自动找到并恢复。
set -u
W=${XFSR_BASE:-/tmp}/f37; TOOL=${TOOL:?}; M=$W/m
pass=0; fail=0
sudo umount "$M" 2>/dev/null; sudo rm -rf "$W"; mkdir -p "$M"
LO=; trap 'sudo umount "$M" 2>/dev/null; [ -n "$LO" ] && sudo losetup -d "$LO" 2>/dev/null' EXIT
one() { # 名字 内容下限 路径下限 命令
	local n=$1 want=$2 wantp=$3; shift 3
	truncate -s 2G "$W/$n.img"; LO=$(sudo losetup -f --show "$W/$n.img")
	sudo mkfs.xfs -q -f -K "$LO"; sudo mount "$LO" "$M"; sudo chown "$(id -u)" "$M"
	python3 - "$M" "$W/$n.gt" <<'PY'
import os, sys, random, hashlib
r, g = sys.argv[1:3]; random.seed(9); o = open(g, "w")
for d in range(20):
    p = f"{r}/dir{d:02d}"; os.mkdir(p)
    for i in range(20):
        n = random.choice((300, 9000, 120000, 700000)); b = random.randbytes(n)
        open(f"{p}/f{i}", "wb").write(b)
        o.write(f"dir{d:02d}/f{i}\t{hashlib.sha256(b).hexdigest()}\n")
PY
	sync
	# 每个文件数据所在的最小扇区（overwrite 用来算应恢复的文件）
	( cd "$M" && for f in dir*/f*; do
		printf '%s\t%s\n' "$f" "$(sudo xfs_bmap "$f" | awk -F'[ :.]+' 'NR>1 && $3 != "hole" { if (!m || $4 < m) m = $4 } END { print m+0 }')"
	done ) > "$W/$n.pos"
	sudo umount "$M"
	eval "$@" >/dev/null 2>&1
	sudo "$TOOL" -q -o "$W/o_$n" "$LO" > "$W/o_$n.log" 2>&1; local rc=$?
	set -- $(sudo python3 - "$W/o_$n" "$W/$n.gt" <<'PY'
import hashlib, os, sys
out, gt = sys.argv[1:3]; want = dict(l.split() for l in open(gt))
sha = lambda p: hashlib.sha256(open(p, "rb").read()).hexdigest()
got = set()
for b, _, fs in os.walk(out + "/files"):
    for f in fs: got.add(sha(os.path.join(b, f)))
paths = sum(1 for k, h in want.items() if os.path.exists(f"{out}/tree/{k}") and sha(f"{out}/tree/{k}") == h)
print(len(got & set(want.values())), paths)
PY
)
	if [ "$rc" = 0 ] && [ "$1" -ge "$want" ] && [ "$2" -ge "$wantp" ]; then
		echo "[f37] PASS: $n 内容 $1（下限 $want）路径 $2（下限 $wantp）"; pass=$((pass+1))
	else
		echo "[f37] FAIL: $n 内容 $1（下限 $want）路径 $2（下限 $wantp）rc=$rc"; fail=$((fail+1))
	fi
	sudo losetup -d "$LO"; LO=; rm -f "$W/$n.img"
}
one wipefs  400 400 'sudo wipefs -a $LO'
one mkswap  400 400 'sudo mkswap $LO'
one ntfs    400 400 'sudo mkfs.ntfs -Q -F $LO'
# LUKS2 头部 16 MiB 覆盖了第一个 AG 的 inode 和目录：只剩内容
command -v cryptsetup >/dev/null && one luks 300 0 \
	'echo -n testpass12345 | sudo cryptsetup luksFormat -q --pbkdf pbkdf2 --pbkdf-force-iterations 1000 $LO -'
# 开头 300 MiB 被写入（如误把镜像 dd 到这块盘）：数据全在被写区域之外的文件都要恢复。
# 应恢复的数量随分配位置在 270–300 之间变化，所以按位置计算
one overwrite 0 0 'sudo dd if=/dev/urandom of=$LO bs=1M count=300 conv=notrunc'
want=$(awk -F'\t' -v lim=$((300 * 2048)) '$2 >= lim' "$W/overwrite.pos" | wc -l)
got=$(sudo python3 - "$W/o_overwrite" "$W/overwrite.gt" "$W/overwrite.pos" <<'PY'
import hashlib, os, sys
out, gt, pos = sys.argv[1:4]
h = dict(l.split() for l in open(gt))
outside = [l.split()[0] for l in open(pos) if int(l.split()[1]) >= 300 * 2048]
got = set()
for b, _, fs in os.walk(out + "/files"):
    for f in fs: got.add(hashlib.sha256(open(os.path.join(b, f), "rb").read()).hexdigest())
print(sum(h[n] in got for n in outside))
PY
)
if [ "$got" = "$want" ] && [ "$want" -gt 200 ]; then echo "[f37] PASS: overwrite 被写区域之外 $got/$want"; pass=$((pass+1))
else echo "[f37] FAIL: overwrite 被写区域之外 $got/$want"; fail=$((fail+1)); fi
# 重新分区，新分区上建 ext4：ext4 元数据覆盖少量文件数据（实测 396 个）
one repart  390 390 'sudo sgdisk -o -n1:2048:+500M $LO && sudo partprobe $LO && sudo mkfs.ext4 -q -E nodiscard ${LO}p1'
echo "[f37] $pass passed, $fail failed"
[ "$fail" -eq 0 ] && echo "[f37] PASS" || exit 1
