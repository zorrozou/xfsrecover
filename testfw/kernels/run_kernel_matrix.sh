#!/bin/bash
# Deleted-file state left on disk by different kernel versions.
#   run_kernel_matrix.sh <tool> <kern-dir> <workdir> [ver...]
# For each kernel: create an XFS image on the host with mkfs features that
# kernel supports, populate it on the host, boot the kernel under qemu
# (TCG, no KVM needed) to delete the tree (umount / crash / remount), then
# recover on the host and grade by SHA-256 and path.
set -u
TOOL=$1; K=$2; W=$3; shift 3
VERS=("$@"); [ ${#VERS[@]} -gt 0 ] || VERS=(4.15.0-213 5.4.0-218 5.15.0-203 6.8.0-149)
declare -A MKFS
MKFS[4.15.0-213]="-m crc=1,finobt=1,rmapbt=0,reflink=0,bigtime=0,inobtcount=0 -i sparse=0,nrext64=0"
MKFS[5.4.0-218]="-m crc=1,finobt=1,rmapbt=1,reflink=1,bigtime=0,inobtcount=0 -i nrext64=0"
MKFS[5.15.0-203]="-m crc=1,finobt=1,rmapbt=1,reflink=1,bigtime=1,inobtcount=1 -i nrext64=0"
MKFS[6.8.0-149]="-m crc=1,finobt=1,rmapbt=1,reflink=1,bigtime=1,inobtcount=1 -i nrext64=1"
mkdir -p "$W"
printf "%-12s %-11s %-4s %-4s %-9s %-6s %s\n" kernel action mode rc exact paths channels
for v in "${VERS[@]}"; do
	# rebuild when the action list in build_initrd.sh is newer than the image
	[ -f "$K/$v/initrd" ] && [ "$K/$v/initrd" -nt "$(dirname "$0")/build_initrd.sh" ] ||
		bash "$(dirname "$0")/build_initrd.sh" "$K" "$v" > /dev/null
	for act in ${ACTIONS:-rm_umount rm_crash rm_remount trunc_umount}; do
		d=$W/$v-$act; sudo rm -rf "$d"; mkdir -p "$d/m"
		truncate -s 1G "$d/img"
		mkfs.xfs -q -f ${MKFS_OVERRIDE:-${MKFS[$v]}} "$d/img" 2> "$d/mkfs.err" || { echo "$v mkfs failed: $(head -1 "$d/mkfs.err")"; continue; }
		sudo mount -o loop "$d/img" "$d/m"; sudo chmod 777 "$d/m"
		python3 - "$d/m" <<'PY'
import os, random, sys
r = random.Random(17); root = os.path.join(sys.argv[1], "tree")
for i in range(8):
    sub = os.path.join(root, "d%d" % i)
    os.makedirs(sub)
    for j in range(4 if i % 2 else 80):
        with open(os.path.join(sub, "file%03d" % j), "wb") as f:
            f.write(r.randbytes(r.randint(1, 300) * 1000))
PY
		( cd "$d/m" && find tree -type f -exec sha256sum {} + ) > "$d/orig.sha"
		sudo umount "$d/m"
		timeout 900 qemu-system-x86_64 -machine q35 -accel tcg -m 1024 -nographic -no-reboot \
			-kernel "$K/$v/vmlinuz" -initrd "$K/$v/initrd" \
			-append "console=ttyS0 panic=-1 xr_action=$act" \
			-drive file="$d/img",format=raw,if=virtio > "$d/qemu.log" 2>&1
		grep -q "XR: MOUNT FAILED" "$d/qemu.log" && { echo "$v $act: guest could not mount"; continue; }
		grep -q "XR: kernel" "$d/qemu.log" || { echo "$v $act: guest did not run"; continue; }
		for mode in full noj; do
		flags=; [ $mode = noj ] && flags=-J
		sudo "$TOOL" -q $flags -o "$d/out_$mode" "$d/img" > "$d/run_$mode.log" 2>&1; rc=$?
		res=$(sudo python3 - "$d/orig.sha" "$d/out_$mode" <<'PY'
import hashlib, json, os, sys
orig = {}
for l in open(sys.argv[1]):
    h, p = l.split(None, 1); orig[h] = p.strip()
o = sys.argv[2]; got = set(); paths = 0
try: m = json.load(open(o + "/manifest.json"))
except Exception: print("0/%d 0 -" % len(orig)); sys.exit()
for e in m["entries"]:
    p = os.path.join(o, e["file"])
    if os.path.isfile(p):
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        if h in orig and h not in got:
            # truncated files come back as <path>.prior next to the live one
            got.add(h); paths += e.get("tree") in ("tree/" + orig[h], "tree/" + orig[h] + ".prior")
ch = ",".join("%s=%d" % (k.split("_")[0], v) for k, v in m["stats"]["channels"].items() if v and k[:2] in ("C1", "C4", "C5", "C8"))
print("%d/%d %d %s" % (len(got), len(orig), paths, ch or "-"))
PY
)
		set -- $res
		printf "%-12s %-11s %-4s %-4s %-9s %-6s %s\n" "$v" "$act" "$mode" "$rc" "$1" "$2" "$3"
		done
	done
done
