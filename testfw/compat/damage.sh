#!/bin/bash
# Damage matrix: one populated 2 GiB XFS image per damage type, recovered
# in salvage mode (-A) when the damage hits live files, graded by SHA-256
# and original path.
#
#   damage.sh <tool> <workdir> [damage...]
set -u
TOOL=$1; W=$2; shift 2
mkdir -p "$W"
ALL=(root_inode dir_blocks inode_chunk1pct log_zeroed_dirty head_10pct tail_10pct \
     reformat_btrfs reformat_vfat reformat_ext4 reformat_xfs_crc0 dd_random_1pct)
CASES=("$@"); [ ${#CASES[@]} -gt 0 ] || CASES=("${ALL[@]}")
build_base() {
	local b=$W/base
	[ -f "$b/img" ] && return
	mkdir -p "$b/mnt"; truncate -s 2G "$b/img"; mkfs.xfs -q -f "$b/img"
	sudo mount -o loop "$b/img" "$b/mnt"; sudo chmod 777 "$b/mnt"
	python3 - "$b/mnt" <<'PY'
import os, random, sys
r = random.Random(5); root = sys.argv[1]
for i in range(20):
    d = os.path.join(root, "proj%02d" % i, "src")
    os.makedirs(d)
    for j in range(60 if i % 2 else 4):
        with open(os.path.join(d, "f%03d.bin" % j), "wb") as f:
            f.write(r.randbytes(r.randint(1, 400) * 1000))
with open(os.path.join(root, "big.bin"), "wb") as f:
    f.write(r.randbytes(200 << 20))
PY
	( cd "$b/mnt" && find . -type f -exec sha256sum {} + | sed 's| \./| |' ) > "$b/orig.sha"
	sudo umount "$b/mnt"
}
damage() {  # damage <case> <img> <mnt>
	local img=$2 m=$3 agb bs
	agb=$(sudo xfs_db -r -c "sb 0" -c "p agblocks" "$img" | awk '{print $3}')
	bs=4096
	case $1 in
	root_inode)   # zero the root directory inode
		sudo dd if=/dev/zero of="$img" bs=512 seek=$(( 128 * 512 / 512 )) count=1 conv=notrunc status=none ;;
	dir_blocks)   # zero every directory data block found by xfs_db
		sudo mount -o loop,ro "$img" "$m"
		for dd_dir in $(sudo find "$m" -mindepth 1 -type d); do
			sudo xfs_bmap "$dd_dir" 2>/dev/null | awk -F'[][: .]+' '/^ *0:/ {print $5}' | while read blk; do
				[ -n "$blk" ] && sudo dd if=/dev/zero of="$img" bs=512 seek=$blk count=8 conv=notrunc status=none
			done
		done
		sudo umount "$m" ;;
	inode_chunk1pct)  # zero 1% of the inode cluster blocks
		python3 - "$img" <<'PY'
import random, struct, sys
f = open(sys.argv[1], "r+b"); data_len = f.seek(0, 2); r = random.Random(3)
hits = []
for off in range(0, data_len, 4096):
    f.seek(off); b = f.read(2)
    if b == b"IN": hits.append(off)
for off in r.sample(hits, max(1, len(hits) // 100)):
    f.seek(off); f.write(bytes(4096))
print("zeroed", max(1, len(hits) // 100), "of", len(hits), "inode blocks")
PY
		;;
	log_zeroed_dirty)  # unclean shutdown after writes, then the log is wiped
		sudo mount -o loop "$img" "$m"; sudo cp -a "$m/proj01" "$m/copy01"; sudo xfs_io -x -c "shutdown" "$m"; sudo umount "$m"
		local ls lb
		ls=$(sudo xfs_db -r -c "sb 0" -c "p logstart" "$img" | awk '{print $3}')
		lb=$(sudo xfs_db -r -c "sb 0" -c "p logblocks" "$img" | awk '{print $3}')
		local agno=$(( ls >> $(sudo xfs_db -r -c "sb 0" -c "p agblklog" "$img" | awk '{print $3}') ))
		local agbno=$(( ls & ((1 << $(sudo xfs_db -r -c "sb 0" -c "p agblklog" "$img" | awk '{print $3}')) - 1) ))
		sudo dd if=/dev/zero of="$img" bs=4096 seek=$(( agno * agb + agbno )) count=$lb conv=notrunc status=none ;;
	head_10pct)   # dd accident: first 10% of the device overwritten with zeros
		sudo dd if=/dev/zero of="$img" bs=1M count=205 conv=notrunc status=none ;;
	tail_10pct)
		sudo dd if=/dev/zero of="$img" bs=1M seek=1843 count=205 conv=notrunc status=none ;;
	dd_random_1pct)   # 1% of all 4 KiB blocks replaced by random data
		python3 - "$img" <<'PY'
import os, random, sys
f = open(sys.argv[1], "r+b"); n = f.seek(0, 2) // 4096; r = random.Random(9)
for b in r.sample(range(n), n // 100):
    f.seek(b * 4096); f.write(os.urandom(4096))
PY
		;;
	reformat_btrfs) sudo mkfs.btrfs -q -f "$img" >/dev/null ;;
	reformat_vfat)  sudo mkfs.vfat "$img" >/dev/null ;;
	reformat_ext4)  sudo mkfs.ext4 -q -F -E nodiscard "$img" ;;
	reformat_xfs_crc0) sudo mkfs.xfs -q -f -K -m crc=0 "$img" ;;
	esac
}
build_base
printf "%-18s %-4s %-11s %-9s %s\n" damage rc exact paths note
for c in "${CASES[@]}"; do
	d=$W/$c; sudo rm -rf "$d"; mkdir -p "$d/mnt"
	cp --sparse=always "$W/base/img" "$d/img"
	damage "$c" "$d/img" "$d/mnt" > "$d/damage.log" 2>&1
	sudo "$TOOL" -q -A -o "$d/out" "$d/img" > "$d/run.log" 2>&1; rc=$?
	[ $rc -eq 1 ] && { sudo "$TOOL" -q -A -F -o "$d/out" "$d/img" > "$d/run.log" 2>&1; rc=F$?; }
	res=$(sudo python3 - "$W/base/orig.sha" "$d/out" <<'PY'
import hashlib, json, os, sys
orig = {}
for l in open(sys.argv[1]):
    h, p = l.split(None, 1); orig[h] = p.strip()
o = sys.argv[2]; got = set(); paths = 0
try: ents = json.load(open(o + "/manifest.json"))["entries"]
except Exception: print("0/%d 0" % len(orig)); sys.exit()
for e in ents:
    p = os.path.join(o, e["file"])
    if os.path.isfile(p):
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        if h in orig and h not in got:
            got.add(h); paths += e.get("tree", "").endswith("/" + orig[h]) or e.get("tree") == "tree/" + orig[h]
print("%d/%d %d" % (len(got), len(orig), paths))
PY
)
	note=$(grep -m1 -oE "backup superblock found|previous filesystem [0-9]|signature [a-z0-9]+|RAW mode|scanning the AG" "$d/run.log")
	printf "%-18s %-4s %-11s %-9s %s\n" "$c" "$rc" ${res% *} ${res#* } "$note"
done
