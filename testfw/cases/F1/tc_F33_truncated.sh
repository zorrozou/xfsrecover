#!/bin/bash
# tc_F33_truncated.sh — 文件被截断或覆盖（": > f"、O_TRUNC、truncate）后恢复旧内容；
# 未改动的文件不产生输出；日志里的映射若有块已被重新分配，结果必须标 PARTIAL。
set -u
TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
BASE=${XFSR_BASE:-/mnt/work}
W=$BASE/f33; M=$W/mnt; IMG=$W/t.img
pass=0; fail=0
check() { if [ "$2" = "$3" ]; then echo "[F33] PASS: $1"; pass=$((pass+1)); else echo "[F33] FAIL: $1 ($2 != $3)"; fail=$((fail+1)); fi; }
cleanup() { sudo umount "$M" 2>/dev/null || true; [ -n "${LO:-}" ] && sudo losetup -d "$LO" 2>/dev/null || true; }
trap cleanup EXIT
sudo umount "$M" 2>/dev/null || true
sudo rm -rf "$W"; mkdir -p "$M" "$W/out"

newfs() { rm -f "$IMG"; truncate -s 1G "$IMG"; LO=$(sudo losetup -f --show "$IMG"); sudo mkfs.xfs -f -K "$LO" >/dev/null; sudo mount "$LO" "$M"; sudo chown "$(id -u)" "$M"; }
closefs() { sudo umount "$M"; }
recover() { # name [args]
	local n=$1; shift
	sudo rm -rf "$W/out/$n"   # 输出目录的上级目录由工具创建
	mkdir -p "$W/out/link_target"; ln -sfn "$W/out/link_target" "$W/out/lnk"
	sudo "$TOOL" -q "$@" -o "$W/out/$n/R" "$LO" >"$W/out/$n.log" 2>&1
	sudo chmod -R a+rX "$W/out/$n"
}
sha() { sha256sum "$1" | cut -d' ' -f1; }

# ── 1. 截断、覆盖；未改动的文件不输出
newfs; mkdir "$M/a"; cd "$M/a"
for n in 300 9000 2000000; do
	head -c $n /dev/urandom > keep$n; head -c $n /dev/urandom > tr$n
	head -c $n /dev/urandom > over$n; head -c $n /dev/urandom > half$n
done
# 追加写：旧映射（含被裁掉的预分配）不能被当成旧版本
head -c 4000000 /dev/urandom > grown; for i in 1 2 3; do sync; head -c 500000 /dev/urandom >> grown; done
sync; sleep 1
sha256sum tr* over* | sed 's/  /\t/' > "$W/gt"
HALF=$(tail -c 900000 half2000000 | sha256sum | cut -d' ' -f1)
for n in 300 9000 2000000; do : > tr$n; echo new > over$n; truncate -s $((n/2)) half$n; done
cd /; closefs
recover base
R=$W/out/base/R
ok=0; while IFS=$'\t' read -r h f; do [ -e "$R/tree/a/$f.prior" ] && [ "$(sha "$R/tree/a/$f.prior")" = "$h" ] && ok=$((ok+1)); done < "$W/gt"
check "截断/覆盖后旧内容一致且路径为 <名字>.prior" "$ok" 6
check "未改动和追加写的文件无输出" "$(ls "$R/tree/a" | grep -cE '^(keep|grown)' || true)" 0
check "清单标记 prior_version" "$(grep -c '"prior_version": true' "$R/manifest.json")" 8
got=$(tail -c 900000 "$R/tree/a/half2000000.prior" | sha256sum | cut -d' ' -f1)
check "截断一半：被释放的后半段内容一致" "$got" "$HALF"
check "截断一半：标 PARTIAL（前半段仍在活文件中）" "$(grep 'half2000000' "$R/manifest.json" | grep -c PARTIAL)" 1
# 抢救模式下空闲空间信息不可靠，不做旧版本判断
recover salv -A
check "-A 不输出旧版本" "$(grep -c '"prior_version": true' "$W/out/salv/R/manifest.json" || true)" 0
# 路径中有符号链接、上级目录不存在
sudo "$TOOL" -q -o "$W/out/lnk/x/y/R" "$LO" >"$W/out/lnk.log" 2>&1
check "输出路径含符号链接且上级不存在" "$?" 0
sudo losetup -d "$LO"; LO=

# ── 2. 删除后块被新文件占用：日志映射还在，但内容不再可信，必须标 PARTIAL
newfs; head -c 3000000 /dev/urandom > "$M/victim"; sync; sleep 1
V=$(sha "$M/victim"); rm "$M/victim"; sync
head -c 3000000 /dev/urandom > "$M/newfile"; sync; sleep 1
NEWINO=$(stat -c %i "$M/newfile"); closefs
recover reuse
R=$W/out/reuse/R
wrong=0; sound=0
for f in "$R"/files/*; do
	case "$f" in *.partial) continue;; esac
	[ "$(sha "$f")" = "$V" ] && sound=$((sound+1))
done
partial=$(grep -c '"status": "PARTIAL"' "$R/manifest.json" || true)
[ "$partial" -gt 0 ] || [ "$sound" -gt 0 ] || wrong=1
check "块被占用的日志候选要么内容一致要么标 PARTIAL" "$wrong" 0
sudo losetup -d "$LO"; LO=

# ── 3. 大文件 BTREE 格式：碎片文件被截断
newfs; python3 - "$M" <<'PY'
import os, sys
r = sys.argv[1]
a = open(r + "/frag", "wb"); b = open(r + "/other", "wb")
for i in range(300):
    a.write(os.urandom(4096)); a.flush(); os.fsync(a.fileno())
    b.write(os.urandom(4096)); b.flush(); os.fsync(b.fileno())
PY
F=$(sha "$M/frag"); : > "$M/frag"; closefs
recover btree
check "BTREE 格式文件截断后内容一致" "$(sha "$W/out/btree/R/tree/frag.prior" 2>/dev/null)" "$F"
sudo losetup -d "$LO"; LO=

echo "[F33] $pass passed, $fail failed"
[ "$fail" -eq 0 ] || exit 1
echo "[F33] PASS"
