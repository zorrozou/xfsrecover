#!/bin/bash
# 旧内核（删除后保留 inode 的 extent 列表）上的 V4 → V4 重格式化，旧备份超级块幸存：
# 新文件系统中由客户机内核删除的文件，不能被划给旧文件系统、按旧几何解码成错误内容。
#   v4_remkfs.sh <tool> <kern-dir> <workdir> [ver]
set -u
TOOL=$1; K=$2; W=$3; v=${4:-4.15.0-213}
d=$W/v4remkfs; sudo umount "$d/m" 2>/dev/null; sudo rm -rf "$d"; mkdir -p "$d/m"
truncate -s 1G "$d/img"
# 旧文件系统：4 AG，写入后让主超级块损坏，mkfs 就不知道旧几何，不会清理旧备份超级块
mkfs.xfs -q -f -K -m crc=0 -d agcount=4 "$d/img" 2>/dev/null
sudo mount -o loop "$d/img" "$d/m"; sudo chmod 777 "$d/m"
python3 - "$d/m" "$d/old.sha" <<'PY'
import hashlib, os, random, sys
r = random.Random(23); root = sys.argv[1]; o = open(sys.argv[2], "w")
for i in range(6):
    p = os.path.join(root, "old%d" % i); os.makedirs(p)
    for j in range(40):
        b = r.randbytes(r.randint(1, 200) * 1000)
        open(os.path.join(p, "o%03d" % j), "wb").write(b)
        o.write(hashlib.sha256(b).hexdigest() + "\n")
PY
sudo umount "$d/m"
dd if=/dev/zero of="$d/img" bs=512 count=1 conv=notrunc status=none
mkfs.xfs -q -f -K -m crc=0 -d agcount=7 "$d/img" 2>/dev/null
# 新文件系统：客户机内核删除 tree
sudo mount -o loop "$d/img" "$d/m"; sudo chmod 777 "$d/m"
python3 - "$d/m" <<'PY'
import os, random, sys
r = random.Random(17); root = os.path.join(sys.argv[1], "tree")
for i in range(8):
    sub = os.path.join(root, "d%d" % i); os.makedirs(sub)
    for j in range(4 if i % 2 else 80):
        open(os.path.join(sub, "file%03d" % j), "wb").write(r.randbytes(r.randint(1, 300) * 1000))
PY
( cd "$d/m" && find tree -type f -exec sha256sum {} + ) > "$d/new.sha"
sudo umount "$d/m"
timeout 900 qemu-system-x86_64 -machine q35 -accel tcg -m 1024 -nographic -no-reboot \
	-kernel "$K/$v/vmlinuz" -initrd "$K/$v/initrd" \
	-append "console=ttyS0 panic=-1 xr_action=rm_umount" \
	-drive file="$d/img",format=raw,if=virtio > "$d/qemu.log" 2>&1
grep -q "XR: kernel" "$d/qemu.log" || { echo "guest did not run"; exit 1; }
bad=0
for mode in full noj; do
	flags=; [ $mode = noj ] && flags=-J
	sudo rm -rf "$d/out_$mode"
	sudo "$TOOL" -q $flags -o "$d/out_$mode" "$d/img" > "$d/run_$mode.log" 2>&1
	sudo python3 - "$d/out_$mode" "$d/new.sha" "$d/old.sha" "$mode" <<'PY'
import hashlib, json, os, sys
out, new, old, mode = sys.argv[1:5]
newh = {l.split()[0] for l in open(new)}; oldh = {l.split()[0] for l in open(old)}
cur = prev = wrong = 0; oldgot = set()
for e in json.load(open(out + "/manifest.json"))["entries"]:
    p = os.path.join(out, e["file"])
    if not e["file"].startswith("files/") or not os.path.isfile(p): continue
    h = hashlib.sha256(open(p, "rb").read()).hexdigest()
    if h in newh:
        if e.get("previous_fs"): prev += 1
        else: cur += 1
    elif h in oldh: oldgot.add(h)
    elif e.get("status") != "PARTIAL" and os.path.getsize(p): wrong += 1
print("%s: 新文件 当前 %d / prev %d（共 %d），旧文件 %d/%d，未标 PARTIAL 的错误内容 %d"
      % (mode, cur, prev, len(newh), len(oldgot), len(oldh), wrong))
# 新文件全部属于当前文件系统、没有错误内容；旧文件下限 150（mkfs 覆盖 AG 0）
sys.exit(0 if cur == len(newh) and not prev and not wrong and len(oldgot) >= 150 else 1)
PY
	[ $? = 0 ] || bad=1
done
exit $bad
