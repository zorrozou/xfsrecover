#!/bin/bash
# 超大地址空间测试：thin 卷虚拟大小 SIZE（默认 40T），块号与 inode 号都超过 32 位，
# 实际只写入很少的数据。用法：huge.sh <工具路径> <输出目录> [SIZE]
# 每轮从 huge 的 thin 快照出发构造故障，互不影响。
set -u
TOOL=$1; OUT=$2; SIZE=${3:-40T}
VG=vgrec; MNT=/data8
mkdir -p "$OUT"
sudo umount "$MNT" 2>/dev/null
for lv in huge_rm huge_sb huge_ag huge_mkfs huge; do
	sudo lvremove -qq -f $VG/$lv 2>/dev/null
done
sudo lvcreate -qq -y -V "$SIZE" -T $VG/pool -n huge || exit 1
DEV=/dev/$VG/huge
sudo mkfs.xfs -f -K "$DEV" | tee "$OUT/mkfs.txt" | head -3
sudo mount "$DEV" "$MNT" || exit 1
sudo chown "$(id -u)" "$MNT"
# 新目录按 AG 轮转，文件落在目录所在 AG：每个 AG 都有数据和 inode
python3 - "$MNT" "$OUT/gt.tsv" <<'PY'
import os, sys, hashlib, random
root, gt = sys.argv[1:3]
random.seed(7)
with open(gt, "w") as g:
    for d in range(120):
        p = os.path.join(root, "top%03d" % d)
        os.mkdir(p)
        for i in range(10):
            n = random.choice((200, 5000, 70000, 3000000))
            data = random.randbytes(n)
            f = os.path.join(p, "file%02d.bin" % i)
            with open(f, "wb") as o:
                o.write(data)
            g.write("%s\t%d\t%s\t%d\n" % (os.path.relpath(f, root), n,
                    hashlib.sha256(data).hexdigest(), os.stat(f).st_ino))
    # 碎片文件：交替写两个文件，迫使 BTREE 格式
    a = os.path.join(root, "top000", "frag_a.bin"); b = os.path.join(root, "top000", "frag_b.bin")
    fa = open(a, "wb"); fb = open(b, "wb"); ha = hashlib.sha256(); hb = hashlib.sha256()
    for i in range(600):
        x = random.randbytes(4096); y = random.randbytes(4096)
        fa.write(x); fa.flush(); os.fsync(fa.fileno()); ha.update(x)
        fb.write(y); fb.flush(); os.fsync(fb.fileno()); hb.update(y)
    fa.close(); fb.close()
    g.write("%s\t%d\t%s\t%d\n" % ("top000/frag_a.bin", 600*4096, ha.hexdigest(), os.stat(a).st_ino))
    g.write("%s\t%d\t%s\t%d\n" % ("top000/frag_b.bin", 600*4096, hb.hexdigest(), os.stat(b).st_ino))
PY
sync
awk -F'\t' '{ if ($4 > m) m = $4 } END { printf "最大 inode 号 %d（2^32=4294967296）\n", m }' "$OUT/gt.tsv" | tee "$OUT/ino.txt"
sudo umount "$MNT"
sudo xfs_db -r -c 'sb 0' -c 'p logstart agcount agblocks' "$DEV" | tee "$OUT/sb.txt"

snap() { sudo lvcreate -qq -s -kn $VG/huge -n "$1"; }
evaluate() { # name
	python3 - "$OUT/gt.tsv" "$OUT/$1" "$1" <<'PY' | tee -a "$OUT/result.txt"
import os, sys, hashlib
gt, out, name = sys.argv[1:4]
want = [l.rstrip("\n").split("\t") for l in open(gt)]
hashes = set(); paths = 0
def sha(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 20), b""):
            h.update(c)
    return h.hexdigest()
for base, _, fs in os.walk(os.path.join(out, "RECOVER", "files")):
    for f in fs:
        hashes.add(sha(os.path.join(base, f)))
for w in want:
    # tree/ 里可能有前缀（如 prev1/），按路径后缀匹配
    pass
tree = os.path.join(out, "RECOVER", "tree"); seen = {}
for base, _, fs in os.walk(tree, followlinks=False):
    for f in fs:
        p = os.path.join(base, f)
        if os.path.exists(p):
            seen.setdefault(os.path.relpath(p, tree), None)
for w in want:
    for pre in ("", "prev1/"):
        if pre + w[0] in seen and sha(os.path.join(tree, pre + w[0])) == w[2]:
            paths += 1; break
ok = sum(w[2] in hashes for w in want)
print("%-10s 内容一致 %d/%d  完整路径 %d" % (name, ok, len(want), paths))
PY
}
run() { # name dev [args]
	local name=$1 dev=$2; shift 2
	sudo rm -rf "$OUT/$name"; mkdir -p "$OUT/$name"
	local t0=$SECONDS
	sudo /usr/bin/time -v "$TOOL" -q "$@" -o "$OUT/$name/RECOVER" "$dev" >"$OUT/$name/out" 2>"$OUT/$name/err"
	local rc=$?
	echo "$name rc=$rc 耗时 $((SECONDS-t0))s 峰值内存 $(awk '/Maximum resident/{print int($6/1024)"MB"}' "$OUT/$name/err")" | tee -a "$OUT/result.txt"
	evaluate "$name"
}

snap huge_rm
sudo mount /dev/$VG/huge_rm "$MNT" && sudo rm -rf "$MNT"/top* && sudo umount "$MNT"
run rm /dev/$VG/huge_rm

snap huge_sb
sudo dd if=/dev/zero of=/dev/$VG/huge_sb bs=4096 count=1 conv=notrunc status=none
run sb /dev/$VG/huge_sb

snap huge_mkfs
sudo mkfs.xfs -f -K -d agcount=64 /dev/$VG/huge_mkfs >/dev/null
run mkfs /dev/$VG/huge_mkfs

for lv in huge_rm huge_sb huge_mkfs huge; do sudo lvremove -qq -f $VG/$lv; done
echo 完成 | tee -a "$OUT/result.txt"
