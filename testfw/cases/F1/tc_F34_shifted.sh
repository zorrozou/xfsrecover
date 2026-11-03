#!/bin/bash
# TAG: partition
# tc_F34_shifted.sh — 分区起点或长度错误：起点后移（文件系统头部缺失）、老式 63 扇区起点、
# 分区比文件系统短、设备被截短且主超级块损坏。结果不完整时退出码必须是 2。
set -u
W=${XFSR_BASE:-/tmp}/f34; TOOL=${TOOL:?}
M=$W/m; pass=0; fail=0
check() { if [ "$2" = "$3" ]; then echo "[f34] PASS: $1"; pass=$((pass+1)); else echo "[f34] FAIL: $1 ($2 != $3)"; fail=$((fail+1)); fi; }
sudo umount "$M" 2>/dev/null; sudo rm -rf "$W"; mkdir -p "$M"
LOS=(); trap 'sudo umount "$M" 2>/dev/null; for l in "${LOS[@]}"; do sudo losetup -d "$l" 2>/dev/null; done' EXIT
attach() { L=$(sudo losetup -f --show "$@"); LOS+=("$L"); }

# 写入 200 个文件，记录哈希与物理位置（第一个到最后一个 512 字节扇区）
populate() { # 输出前缀
	sudo chown "$(id -u)" "$M"
	python3 - "$M" <<'PY'
import os, sys, random
r = sys.argv[1]; random.seed(5)
for d in range(20):
    p = f"{r}/d{d:02d}"; os.mkdir(p)
    for i in range(10):
        with open(f"{p}/f{i}", "wb") as o:
            o.write(random.randbytes(random.choice((500, 9000, 120000))))
PY
	sync
	( cd "$M" && find . -type f -printf '%P\n' | while read -r f; do
		printf '%s\t%s\t%s\n' "$f" "$(sha256sum "$f" | cut -d' ' -f1)" \
			"$(sudo xfs_bmap "$f" | awk -F'[ :.]+' 'NR>1 && $3 != "hole" { if (!m || $4 < m) m = $4; if ($5 > x) x = $5 } END { print m+0, x+0 }')"
	done ) > "$1.gt"
}
# grade <输出目录> <gt> <有效扇区下限> <有效扇区上限>：打印 "一致数 应有数"
grade() {
	sudo python3 - "$@" <<'PY'
import hashlib, os, sys
out, gt, lo, hi = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
got = set()
for base, _, fs in os.walk(out + "/files"):
    for f in fs:
        got.add(hashlib.sha256(open(os.path.join(base, f), "rb").read()).hexdigest())
want = exact = 0
for l in open(gt):
    name, h, pos = l.rstrip("\n").split("\t")
    a, b = map(int, pos.split())
    if a >= lo and b < hi:
        want += 1
        exact += h in got
print(exact, want)
PY
}

# ── 1. 分区起点后移 1 个 AG + 1 MiB
truncate -s 2G "$W/a.img"; attach "$W/a.img"; sudo mkfs.xfs -q -f -K "$L"; sudo mount "$L" "$M"; populate "$W/a"; sudo umount "$M"
AGB=$(sudo xfs_db -r -c 'sb 0' -c 'p agblocks' "$L" | awk '{print $3}'); sudo losetup -d "$L"
OFF=$((AGB * 4096 + 1048576)); attach -o "$OFF" "$W/a.img"
sudo "$TOOL" -q -o "$W/o1" "$L" > "$W/o1.log" 2>&1; rc=$?
check "起点后移：退出码 2（头部缺失）" "$rc" 2
check "起点后移：给出提示" "$(grep -c 'before this device' "$W/o1.log")" 1
set -- $(grade "$W/o1" "$W/a.gt" $((OFF / 512)) 99999999999)
check "起点后移：数据在缺失区之外的文件全部一致（应有 $2）" "$1" "$2"
[ "$2" -gt 50 ] || check "起点后移：样本足够" "$2" ">50"
check "设备映射已清理" "$(sudo dmsetup ls | grep -c xfsrecover_)" 0
sudo losetup -d "$L"
# 同样的情况，输入是普通文件（头部被切掉的镜像）
dd if="$W/a.img" of="$W/a2.img" bs=1M skip=$((OFF / 1048576)) status=none
sudo "$TOOL" -q -o "$W/o1f" "$W/a2.img" > "$W/o1f.log" 2>&1; rc=$?
check "头部被切的镜像文件：退出码 2" "$rc" 2
set -- $(grade "$W/o1f" "$W/a.gt" $((OFF / 512)) 99999999999)
check "头部被切的镜像文件：一致（应有 $2）" "$1" "$2"
check "镜像用的 loop 已解除" "$(sudo losetup -j "$W/a2.img" | wc -l)" 0

# ── 2. 老式 63 扇区起点（不是 1 MiB 对齐），主超级块也损坏
truncate -s 2G "$W/b.img"; attach -o 32256 "$W/b.img"; sudo mkfs.xfs -q -f -K "$L"; sudo mount "$L" "$M"; populate "$W/b"; sudo umount "$M"; sudo losetup -d "$L"
sudo dd if=/dev/zero of="$W/b.img" bs=512 seek=63 count=1 conv=notrunc status=none
attach "$W/b.img"
sudo "$TOOL" -q -o "$W/o2" "$L" > "$W/o2.log" 2>&1; rc=$?
check "63 扇区起点：退出码 0" "$rc" 0
set -- $(grade "$W/o2" "$W/b.gt" 0 99999999999)
check "63 扇区起点：全部一致" "$1 $2" "200 200"
sudo losetup -d "$L"

# ── 3. 分区比文件系统短：起点正确，尾部缺失
truncate -s 2G "$W/c.img"; attach -o 1048576 "$W/c.img"; sudo mkfs.xfs -q -f -K "$L"; sudo mount "$L" "$M"; populate "$W/c"; sudo umount "$M"; sudo losetup -d "$L"
truncate -s 1300M "$W/c.img"; attach "$W/c.img"
sudo "$TOOL" -q -o "$W/o3" "$L" > "$W/o3.log" 2>&1; rc=$?
check "分区偏短：退出码 2" "$rc" 2
check "分区偏短：给出提示" "$(grep -c 'shorter than the filesystem' "$W/o3.log")" 1
set -- $(grade "$W/o3" "$W/c.gt" 0 $(((1300 - 1) * 2048)))
check "分区偏短：数据在设备内的文件全部一致（应有 $2）" "$1" "$2"
sudo losetup -d "$L"

# ── 4. 设备被截短，主超级块也损坏：备份超级块比设备长，靠 AGF 确认
truncate -s 2G "$W/d.img"; attach "$W/d.img"; sudo mkfs.xfs -q -f -K "$L"; sudo mount "$L" "$M"; populate "$W/d"; sudo umount "$M"; sudo losetup -d "$L"
truncate -s 1200M "$W/d.img"; sudo dd if=/dev/zero of="$W/d.img" bs=512 count=1 conv=notrunc status=none; attach "$W/d.img"
sudo "$TOOL" -q -o "$W/o4" "$L" > "$W/o4.log" 2>&1; rc=$?
check "截短且主超级块损坏：退出码 2" "$rc" 2
set -- $(grade "$W/o4" "$W/d.gt" 0 $((1199 * 2048)))
check "截短且主超级块损坏：一致（应有 $2）" "$1" "$2"
sudo losetup -d "$L"

# ── 5. 整数个 AG 的后移：备份超级块恰好对齐，不能被当成同一位置
truncate -s 2G "$W/e.img"; attach "$W/e.img"; sudo mkfs.xfs -q -f -K "$L"; sudo mount "$L" "$M"; populate "$W/e"; sudo umount "$M"
AGB=$(sudo xfs_db -r -c 'sb 0' -c 'p agblocks' "$L" | awk '{print $3}'); sudo losetup -d "$L"
OFF=$((AGB * 4096)); attach -o "$OFF" "$W/e.img"
sudo "$TOOL" -q -o "$W/o5" "$L" > "$W/o5.log" 2>&1; rc=$?
check "整数 AG 后移：退出码 2" "$rc" 2
set -- $(grade "$W/o5" "$W/e.gt" $((OFF / 512)) 99999999999)
check "整数 AG 后移：一致（应有 $2）" "$1" "$2"
sudo losetup -d "$L"

echo "[f34] $pass passed, $fail failed"
[ "$fail" -eq 0 ] && echo "[f34] PASS" || exit 1
