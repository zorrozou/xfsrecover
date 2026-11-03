#!/bin/bash
# Compatibility matrix: one delete-and-recover round per mkfs/mount
# configuration, graded by SHA-256 and original path.
#
#   matrix.sh <tool> <workdir> [config-name...]
#
# Each round: mkfs on a 1 GiB loop image, populate a tree (small files,
# short-form and block directories, a fragmented BTREE file, a symlink),
# rm -rf, sync, wait for inode inactivation, umount, recover, grade.
set -u
TOOL=$1; W=$2; shift 2
mkdir -p "$W"
declare -A MKFS MOUNT
MKFS[default]="";                     MOUNT[default]=""
MKFS[v4]="-m crc=0";                  MOUNT[v4]=""
MKFS[v4_noftype]="-m crc=0 -n ftype=0"; MOUNT[v4_noftype]=""
MKFS[bs1k]="-b size=1024";            MOUNT[bs1k]=""
MKFS[bs2k]="-b size=2048";            MOUNT[bs2k]=""
MKFS[bs64k]="-b size=65536";          MOUNT[bs64k]=""
MKFS[isize1k]="-i size=1024";         MOUNT[isize1k]=""
MKFS[isize2k]="-i size=2048";         MOUNT[isize2k]=""
MKFS[v4_isize256]="-m crc=0 -i size=256"; MOUNT[v4_isize256]=""
MKFS[dir8k]="-n size=8192";           MOUNT[dir8k]=""
MKFS[dir64k]="-n size=65536";         MOUNT[dir64k]=""
MKFS[normap]="-m rmapbt=0,reflink=0"; MOUNT[normap]=""
MKFS[nofinobt]="-m finobt=0";         MOUNT[nofinobt]=""
MKFS[nosparse]="-i sparse=0";         MOUNT[nosparse]=""
MKFS[ag8]="-d agcount=8 -l size=64m";          MOUNT[ag8]=""
MKFS[nonrext64]="-i nrext64=0";       MOUNT[nonrext64]=""
MKFS[nobigtime]="-m bigtime=0";       MOUNT[nobigtime]=""
MKFS[exchange]="-i exchange=1";       MOUNT[exchange]=""
MKFS[parent]="-n parent=1";           MOUNT[parent]=""
MKFS[metadir]="-m metadir=1";         MOUNT[metadir]=""
MKFS[quota]="";                       MOUNT[quota]="-o uquota,gquota"
MKFS[sect4k]="-s size=4096";          MOUNT[sect4k]=""
CONFIGS=("$@"); [ ${#CONFIGS[@]} -gt 0 ] || CONFIGS=(default v4 v4_noftype bs1k bs2k bs64k isize1k isize2k v4_isize256 dir8k dir64k normap nofinobt nosparse ag8 nonrext64 nobigtime exchange parent metadir quota sect4k)
printf "%-12s %-6s %-9s %-9s %-6s %s\n" config rc exact paths secs note
for c in "${CONFIGS[@]}"; do
	d=$W/$c; sudo umount "$d/mnt" 2>/dev/null; sudo rm -rf "$d"; mkdir -p "$d/mnt"
	truncate -s 1G "$d/img"
	if ! mkfs.xfs -q -f ${MKFS[$c]} "$d/img" > "$d/mkfs.log" 2>&1; then
		printf "%-12s %s\n" "$c" "mkfs unsupported: $(head -1 "$d/mkfs.log")"; continue
	fi
	if ! sudo mount -o loop ${MOUNT[$c]} "$d/img" "$d/mnt" 2> "$d/mount.log"; then
		printf "%-12s %s\n" "$c" "mount unsupported: $(head -1 "$d/mount.log")"; continue
	fi
	sudo chmod 777 "$d/mnt"
	python3 - "$d/mnt" <<'PY'
import os, random, sys
r = random.Random(11); root = os.path.join(sys.argv[1], "tree")
for i in range(12):
    sub = os.path.join(root, "dir%02d" % i, "sub")
    os.makedirs(sub)
    n = 3 if i % 3 == 0 else 120          # short-form and block/leaf dirs
    for j in range(n):
        with open(os.path.join(sub, "file_%03d.dat" % j), "wb") as f:
            f.write(r.randbytes(r.randint(1, 200) * 1000 + r.randint(0, 999)))
os.symlink("dir00/sub/file_000.dat", os.path.join(root, "link"))
PY
	# fragmented (BTREE-format) file: interleave synced 4k appends
	sudo umount "$d/mnt"; sudo mount -o loop,allocsize=4k ${MOUNT[$c]} "$d/img" "$d/mnt"
	for k in $(seq 0 79); do
		head -c 4096 /dev/urandom | dd of="$d/mnt/tree/frag.bin" bs=4096 seek=$k conv=notrunc oflag=sync status=none
		head -c 4096 /dev/urandom > "$d/mnt/tree/pad$k"
	done
	rm -f "$d/mnt/tree"/pad*
	( cd "$d/mnt" && find tree -type f -exec sha256sum {} + ) > "$d/orig.sha"
	sync; rm -rf "$d/mnt/tree"; sync; sleep 5
	sudo umount "$d/mnt"
	t0=$(date +%s)
	sudo "$TOOL" -q -o "$d/out" "$d/img" > "$d/run.log" 2>&1; rc=$?
	t1=$(date +%s)
	res=$(sudo python3 - "$d/orig.sha" "$d/out" <<'PY'
import hashlib, json, os, sys
orig = {}
for l in open(sys.argv[1]):
    h, p = l.split(None, 1); orig.setdefault(h, []).append(p.strip())
o = sys.argv[2]; got = set(); named = set()
try:
    ents = json.load(open(o + "/manifest.json"))["entries"]
except Exception:
    print("0/%d 0" % len(orig)); sys.exit()
for e in ents:
    p = os.path.join(o, e["file"])
    if not os.path.isfile(p): continue
    h = hashlib.sha256(open(p, "rb").read()).hexdigest()
    if h in orig:
        got.add(h)
        if any(e.get("tree", "") == "tree/" + x for x in orig[h]): named.add(h)
print("%d/%d %d" % (len(got), len(orig), len(named)))
PY
)
	note=$(grep -m1 -E "WARNING|unsupported|best-effort" "$d/run.log" | cut -c1-60)
	printf "%-12s %-6s %-9s %-9s %-6s %s\n" "$c" "$rc" ${res% *} ${res#* } $((t1 - t0)) "$note"
done
