#!/bin/bash
# TAG: fault coverage
# tc_F10_fault_matrix.sh — error-path robustness.
#
# Builds one image with every kind of evidence (deleted regular files of
# several sizes, a BTREE-format file, short-form / block / leaf directories,
# inline and remote symlinks, local and remote xattrs, reflinked data,
# journal activity), then runs the fault-injection build (xfsrecover-fi)
# once per (libc call, Nth invocation) pair.  Every run must terminate on
# its own (no hang), must not die from a signal, and must exit 0, 1 or 2.
set -u
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"
die() { echo "FAIL: $*"; exit 1; }
FI=${TOOL_FI:-$(dirname "$TOOL")/../test/xfsrecover-fi}
W=${XFSR_BASE:-/tmp}/f10
IMG=$W/img; MNT=$W/mnt; OUT=$W/out
sudo umount "$MNT" 2>/dev/null; sudo rm -rf "$W"; mkdir -p "$MNT"
truncate -s 1G "$IMG"
mkfs.xfs -q -f -l size=64m "$IMG" || die "mkfs"
sudo mount -o loop "$IMG" "$MNT" || die "mount"; sudo chmod 777 "$MNT"
mkdir -p "$MNT/sf" "$MNT/blk" "$MNT/leaf" "$MNT/keep"
for i in 1 2 3; do echo "small $i" > "$MNT/sf/s$i"; done
for i in $(seq 1 60); do head -c 3000 /dev/urandom > "$MNT/blk/file_with_long_name_$i"; done
for i in $(seq 1 600); do echo "$i" > "$MNT/leaf/entry_number_$i"; done
for i in 1 2 3 4 5; do head -c $((i * 150000)) /dev/urandom > "$MNT/keep/d$i"; done
# BTREE-format file: interleave small appends with another file
for k in $(seq 0 40); do
	dd if=/dev/urandom of="$MNT/keep/frag" bs=4k count=1 seek=$((k * 2)) conv=notrunc oflag=sync status=none
	dd if=/dev/urandom of="$MNT/keep/pad$k" bs=4k count=1 oflag=sync status=none
done
ln -s short "$MNT/keep/l1"; ln -s "$(head -c 900 /dev/zero | tr '\0' x)" "$MNT/keep/l2"
setfattr -n user.small -v hello "$MNT/keep/d1" 2>/dev/null
setfattr -n user.big -v "$(head -c 3000 /dev/zero | tr '\0' y)" "$MNT/keep/d2" 2>/dev/null
cp --reflink=always "$MNT/keep/d3" "$MNT/keep/d3.ref" 2>/dev/null
printf '%%PDF-1.4\n1 0 obj\n%%%%EOF\n' > "$MNT/keep/doc.pdf"
sync
rm -rf "$MNT/blk" "$MNT/leaf" "$MNT/keep/frag" "$MNT/keep/d4" "$MNT/keep/doc.pdf"
sudo umount "$MNT"

fails=0; runs=0; early=0
run() {  # run <spec> [extra args...]
	local spec=$1; shift
	sudo rm -rf "$OUT"
	sudo env XFSR_FAULT="$spec" timeout 120 "$FI" -q "$@" -o "$OUT" "$IMG" >"$W/last.log" 2>&1
	local rc=$?
	runs=$((runs + 1))
	[ $rc -eq 1 ] && early=$((early + 1))
	if [ $rc -gt 2 ]; then
		echo "FAIL: XFSR_FAULT=$spec $* rc=$rc"; fails=$((fails + 1))
	fi
}
# the baseline must succeed and actually recover the deleted files
run ""
grep -q "^  Files recovered: *[1-9]" "$W/last.log" || die "baseline recovered nothing"
sudo test -f "$OUT/manifest.json" || die "baseline wrote no manifest"
for f in malloc calloc realloc strdup strndup pread write open close mkstemp \
         rename fsync ftruncate mkdir symlink fdopen fopen fclose fflush \
         realpath lseek fstat; do
	for n in 1 2 3 4 5 6 8 10 13 17 23 30 40 55 75 100 140 200 300 450 700 1000 1600 2500; do
		run "$f:$n"
	done
	run "$f:1:0"
	run "$f:20:0"
done
for n in 1 3 10 30 100 300; do run "pread:$n" -r -s; run "malloc:$n" -r -s; done
# output write failures must be reported with exit status 2
run "write:3:0"
grep -q "output errors" "$W/last.log" || die "write failure not reported"
echo "fault matrix: $runs runs, $fails failures, $early early exits"
# most faults hit the recovery itself, not start-up
[ "$early" -lt $((runs / 2)) ] || die "too many runs stopped before recovery ($early)"
[ "$fails" -eq 0 ]
