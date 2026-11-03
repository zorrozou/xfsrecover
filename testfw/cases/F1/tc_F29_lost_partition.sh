#!/bin/bash
# TAG: partition
# tc_F29_lost_partition.sh — the partition table of a disk is wiped; the
# XFS filesystem in partition 2 (at 1 GiB + 1 MiB) is intact.  Run on the
# whole disk, the tool must find the filesystem at its offset and recover
# through a read-only loop device (detached afterwards).  Second round:
# the filesystem's primary superblock is destroyed too, so the start must
# be derived from two backup superblocks.
set -u
W=${XFSR_BASE:-/tmp}/f29; TOOL=${TOOL:?}
sudo rm -rf "$W"; mkdir -p "$W/m"
truncate -s 2G "$W/disk"
sudo sgdisk -n1:2048:+1G -n2:0:0 "$W/disk" >/dev/null
L=$(sudo losetup -P -f --show "$W/disk")
sudo mkfs.xfs -q -f "${L}p2"
sudo mount "${L}p2" "$W/m"; sudo chmod 777 "$W/m"; mkdir "$W/m/d"
for i in $(seq 1 50); do head -c $((i * 3001)) /dev/urandom > "$W/m/d/f$i"; done
( cd "$W/m" && find . -type f -exec sha256sum {} + | sed 's| \./| |' ) > "$W/orig.sha"
sudo umount "$W/m"; sudo losetup -d "$L"
sudo sgdisk -Z "$W/disk" >/dev/null 2>&1
fail=0
grade() {
	sudo python3 - "$W/orig.sha" "$1" "$2" <<'PY'
import hashlib, json, os, sys
orig = {}
for l in open(sys.argv[1]):
    h, p = l.split(None, 1); orig[h] = p.strip()
o = sys.argv[2]; got = set(); paths = 0
for e in json.load(open(o + "/manifest.json"))["entries"]:
    p = os.path.join(o, e["file"])
    if os.path.isfile(p):
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        if h in orig and h not in got: got.add(h); paths += e.get("tree") == "tree/" + orig[h]
print("[f29] %s: exact %d/%d paths %d" % (sys.argv[3], len(got), len(orig), paths))
sys.exit(0 if len(got) == len(orig) == paths else 1)
PY
}
for round in intact primary-sb-lost; do
	if [ $round = primary-sb-lost ]; then
		sudo dd if=/dev/zero of="$W/disk" bs=512 seek=$(( (1024 + 1) * 2048 )) count=1 conv=notrunc status=none
	fi
	sudo "$TOOL" -q -A -o "$W/out_$round" "$W/disk" > "$W/$round.log" 2>&1 || { echo "[f29] FAIL: rc"; fail=1; }
	grep -q "found at byte offset 1074790400" "$W/$round.log" || { echo "[f29] FAIL: offset not found"; fail=1; }
	losetup -a | grep -q "$W/disk" && { echo "[f29] FAIL: loop device left behind"; fail=1; }
	grade "$W/out_$round" "$round" || fail=1
done
sudo rm -rf "$W"
[ $fail -eq 0 ] && echo "[f29] PASS" || exit 1
