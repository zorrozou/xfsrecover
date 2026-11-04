#!/bin/bash
# tc_F35_read_errors.sh — 设备上有真实读错误（dm error 段）：不崩溃，错误区之外的文件
# 全部一致，错误区内的文件标 PARTIAL，退出码 2。
set -u
W=${XFSR_BASE:-/tmp}/f35; TOOL=${TOOL:?}
M=$W/m; pass=0; fail=0
check() { if [ "$2" = "$3" ]; then echo "[f35] PASS: $1"; pass=$((pass+1)); else echo "[f35] FAIL: $1 ($2 != $3)"; fail=$((fail+1)); fi; }
sudo umount "$M" 2>/dev/null; sudo dmsetup remove xrf35 2>/dev/null
sudo rm -rf "$W"; mkdir -p "$M"
truncate -s 2G "$W/img"; L=$(sudo losetup -f --show "$W/img")
trap 'sudo umount "$M" 2>/dev/null; sudo dmsetup remove xrf35 2>/dev/null; sudo losetup -d "$L" 2>/dev/null' EXIT
sudo mkfs.xfs -q -f -K "$L"; sudo mount "$L" "$M"; sudo chown "$(id -u)" "$M"
python3 - "$M" <<'PY'
import os, sys, random
r = sys.argv[1]; random.seed(6)
for d in range(40):
    p = f"{r}/d{d:02d}"; os.mkdir(p)
    for i in range(10):
        with open(f"{p}/f{i}", "wb") as o:
            o.write(random.randbytes(random.choice((500, 9000, 120000, 900000))))
PY
sync; sleep 1
( cd "$M" && find . -type f -printf '%P\n' | while read -r f; do
	printf '%s\t%s\t%s\n' "$f" "$(sha256sum "$f" | cut -d' ' -f1)" \
		"$(sudo xfs_bmap "$f" | awk -F'[ :.]+' 'NR>1 && $3 != "hole" { if (!m || $4 < m) m = $4; if ($5 > x) x = $5 } END { print m+0, x+0 }')"
done ) > "$W/gt"
rm -rf "$M"/d*; sudo umount "$M"
S=$(sudo blockdev --getsz "$L")
LOGB=$(sudo xfs_db -r -c 'sb 0' -c 'p logstart' "$L" | awk '{print $3}')
AGB=$(sudo xfs_db -r -c 'sb 0' -c 'p agblocks' "$L" | awk '{print $3}')
LOGS=$(( ( (LOGB >> $(sudo xfs_db -r -c 'sb 0' -c 'p agblklog' "$L" | awk '{print $3}')) * AGB + (LOGB & ((1 << $(sudo xfs_db -r -c 'sb 0' -c 'p agblklog' "$L" | awk '{print $3}')) - 1)) ) * 8 ))

# errmap <名字> <起始扇区> <长度>
errmap() {
	printf '0 %s linear %s 0\n%s %s error\n%s %s linear %s %s\n' "$2" "$L" "$2" "$3" \
		$(($2 + $3)) $((S - $2 - $3)) "$L" $(($2 + $3)) | sudo dmsetup create xrf35
	sudo "$TOOL" -q -o "$W/o_$1" /dev/mapper/xrf35 > "$W/o_$1.log" 2>&1; RC=$?
	sudo dmsetup remove xrf35
}
# grade <输出目录> <错误区起点> <错误区长度>：打印 "错误区外一致数 错误区外文件数 错误区内文件被当作完整的数"
grade() {
	sudo python3 - "$@" "$W/gt" <<'PY'
import hashlib, json, os, sys
out, lo, ln, gt = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
hi = lo + ln
sound = {}
for e in json.load(open(out + "/manifest.json"))["entries"]:
    p = os.path.join(out, e["file"])
    if os.path.isfile(p) and e["file"].startswith("files/"):
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        sound[h] = e.get("status") != "PARTIAL"
ok = want = wrong = 0
inside = {}
for l in open(gt):
    name, h, pos = l.rstrip("\n").split("\t")
    a, b = map(int, pos.split())
    if b < lo or a >= hi:
        want += 1
        ok += h in sound
        if h not in sound:
            print("missing outside:", name, a, b, file=sys.stderr)
# 错误区内的文件：内容不可能完整，清单中不能有未标 PARTIAL 但内容不对的输出
for e in json.load(open(out + "/manifest.json"))["entries"]:
    if e.get("type", "") == "C4" and e.get("status") != "PARTIAL":
        p = os.path.join(out, e["file"])
        h = hashlib.sha256(open(p, "rb").read()).hexdigest() if os.path.isfile(p) else ""
        if os.path.isfile(p) and os.path.getsize(p) and h not in {l.split("\t")[1] for l in open(gt)}:
            wrong += 1
print(ok, want, wrong)
PY
}
# 1. 文件数据区 64 MiB 坏块
A=$((S / 4 + 2048)); errmap data $A 131072
check "数据区坏块：退出码 2" "$RC" 2
check "数据区坏块：汇总读错误" "$(grep -c 'read errors on the device' "$W/o_data.log")" 1
set -- $(grade "$W/o_data" $A 131072)
check "数据区坏块：错误区外全部一致（应有 $2）" "$1" "$2"
check "数据区坏块：没有未标 PARTIAL 的错误内容" "$3" 0
[ "$(grep -c '"PARTIAL"' "$W/o_data/manifest.json")" -gt 0 ] && check "数据区坏块：有 PARTIAL 输出" 1 1 || check "数据区坏块：有 PARTIAL 输出" 0 1

# 2. AG 1 开头（超级块、AGF、AGI、btree 根）坏块
A=$((AGB * 8)); errmap aghdr $A 256
check "AG 头坏块：不崩溃，退出码 2" "$RC" 2
set -- $(grade "$W/o_aghdr" $A 256)
check "AG 头坏块：错误区外全部一致（应有 $2）" "$1" "$2"

# 紧挨坏块的文件：页缓存按大页读，一个坏扇区会让同一页里的好块也读失败；
# 逐块重试改用直接 I/O 后应完整读出，且不标 PARTIAL
check "AG 头坏块：紧挨错误区的文件不标 PARTIAL" "$(sudo grep -c '"tree": "tree/d01/f0"' "$W/o_aghdr/manifest.json") $(sudo grep '"tree": "tree/d01/f0"' "$W/o_aghdr/manifest.json" | grep -c PARTIAL)" "1 0"

# 3. 日志开头坏块：记录丢失，只能靠其他通道，不能崩溃
errmap log "$LOGS" 2048
check "日志开头坏块：不崩溃，退出码 2" "$RC" 2

# 4. 日志未使用部分的坏块：其余记录不受影响（曾因一处读错误放弃整个日志）
LOGN=$(sudo xfs_db -r -c 'sb 0' -c 'p logblocks' "$L" | awk '{print $3}')
A=$((LOGS + LOGN * 8 - 2048)); errmap logtail $A 2048
check "日志尾部坏块：退出码 2" "$RC" 2
check "日志尾部坏块：日志记录仍被使用" "$(grep -c '"type": "C4"' "$W/o_logtail/manifest.json")" 400

# 5. 设备接近末尾的坏块
A=$((S - 8192)); errmap tail $A 4096
check "设备末尾坏块：退出码 2" "$RC" 2
set -- $(grade "$W/o_tail" $A 4096)
check "设备末尾坏块：其余文件一致（应有 $2）" "$1" "$2"

echo "[f35] $pass passed, $fail failed"
[ "$fail" -eq 0 ] && echo "[f35] PASS" || exit 1
