#!/bin/bash
# TAG: reformat raw
# tc_F31_review_regressions.sh — defects found by code review of P1-P4.
#   a) raw mode with no superblock at all: V5 directory names still parsed
#      (a fabricated all-zero UUID must not make every block "foreign").
#   b) damaged-UUID directory block in free space: still parsed normally, and
#      it must not create an earlier-filesystem entry.
#   c) earlier fs with 8 KiB directory blocks under a 4 KiB-dirblock fs: names
#      read from the whole directory block, not its first filesystem block.
#   d) strict mode with multi-block directories: deleted names still found.
set -u
. "$(dirname "$0")/../../inject/inject_common.sh"
INJ_SIZE_MB=1024 inject_init f31
trap inject_done EXIT
fail=0
populate() {
	mkdir -p "$MNT/dir1"
	for i in $(seq 1 300); do head -c 5000 /dev/urandom > "$MNT/dir1/long_file_name_number_$i"; done
	sync
}
names() { sudo python3 -c "
import json,sys
m=json.load(open(sys.argv[1]+'/manifest.json'))
print(sum(1 for e in m['entries'] if e.get('tree','').split('/')[-1].startswith('long_file_name_number_')))" "$1"; }
check() { if [ "$2" -ge "$3" ]; then echo "[f31] ok: $1 ($2)"; else echo "[f31] FAIL: $1 ($2 < $3)"; fail=1; fi; }
# a) no superblock at all; the directory and its files live outside AG 0, so
#    a fabricated one-AG geometry cannot decode their extent maps.  Names must
#    come from the swept directory blocks; contents must be right or absent,
#    never bytes from the wrong place.
# agsize is not a power of two: only then does an encoded fsblock differ
# from a linear block, which is what a wrong geometry gets wrong.
inject_mkfs -d agsize=240m; mkdir "$MNT/x1" "$MNT/x2" "$MNT/x3"; populate
( cd "$MNT" && sha256sum dir1/* ) > "$OUT/a.sha"
ag=$(sudo xfs_io -c "bmap -v" "$MNT/dir1/long_file_name_number_1" | awk 'NR==3 {print $4}')
echo "[f31] a: first file is in AG $ag"
[ "$ag" != 0 ] || { echo "[f31] FAIL: fixture: file in AG 0"; fail=1; }
sudo umount "$MNT"; inj_zero_all_sbs "$DEV"
# no -a/-i: the geometry must be derived from the dinodes themselves
sudo "$TOOL" -q -F -o "$OUT/a" "$DEV" > "$OUT/a.log" 2>&1
check "raw mode keeps V5 names" "$(names "$OUT/a")" 300
grep -q "previous filesystem" "$OUT/a.log" && { echo "[f31] FAIL: raw mode invented a previous fs"; fail=1; }
read exact wrong <<<"$(sudo python3 - "$OUT/a.sha" "$OUT/a" <<'PY'
import hashlib, json, os, sys
want = {l.split()[0] for l in open(sys.argv[1])}
o = sys.argv[2]; exact = wrong = 0
for e in json.load(open(o + "/manifest.json"))["entries"]:
    if e.get("tree", "").split("/")[-1].startswith("long_file_name_number_"):
        p = os.path.join(o, e["file"])
        if hashlib.sha256(open(p, "rb").read()).hexdigest() in want: exact += 1
        else: wrong += 1
print(exact, wrong)
PY
)"
echo "[f31] a: named outputs: exact $exact, wrong content $wrong"
check "raw mode content under named outputs" "${exact:-0}" 300
[ "${wrong:-1}" -eq 0 ] || { echo "[f31] FAIL: wrong bytes exported under real file names"; fail=1; }
# remount: sync only forces the log; a directory block deleted before its
# first writeback never reaches the disk at all
cycle() { sudo umount "$MNT"; sudo mount -o noatime "$DEV" "$MNT"; }
# b)
inject_mkfs; populate; cycle; rm -rf "$MNT/dir1"; sync; sleep 2; sudo umount "$MNT"
sudo python3 - "$DEV" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
n = 0
with open(sys.argv[1], "r+b") as f:
    for off in range(0, len(data), 4096):
        if data[off:off+4] in (b"XDD3", b"XDB3"):
            f.seek(off + 24); f.write(b"\xaa" * 16); n += 1   # hdr.uuid only: CRC now wrong
print("[f31] damaged", n, "dir block UUIDs")
sys.exit(0 if n else 3)
PY
[ $? -eq 0 ] || { echo "[f31] FAIL: fixture: no directory block on disk"; fail=1; }
# -J: the journal would supply the names and hide the block being dropped
sudo "$TOOL" -q -J -X -o "$OUT/b" "$DEV" > "$OUT/b.log" 2>&1
grep -q "previous filesystem" "$OUT/b.log" && { echo "[f31] FAIL: damaged blocks created a previous fs"; fail=1; }
check "damaged-UUID dir blocks still give names" "$(names "$OUT/b")" 300
# c) mkfs overwrites the first inode chunks and the first directory block, so
#    not all 300 files survive.  The block at the end of the directory must be
#    parsed over its full 8 KiB: more entries than 4 KiB can hold (about 100).
inject_mkfs -n size=8192; mkdir -p "$MNT/dir1"
# 500 entries: three 8K blocks (about 200 per block), so a surviving middle
# block is full and its entries run well past the first 4 KiB
for i in $(seq 1 500); do : > "$MNT/dir1/long_file_name_number_$i"; done
sync; sudo umount "$MNT"
sudo mkfs.xfs -q -f -K "$DEV"
sudo "$TOOL" -X -o "$OUT/c" "$DEV" > "$OUT/c.log" 2>&1
grep -q "previous filesystem 1" "$OUT/c.log" || { echo "[f31] FAIL: no previous fs"; fail=1; }
n=$(grep -oE "C3: dir block .* entries=[0-9]+" "$OUT/c.log" | grep -oE "[0-9]+$" | sort -n | tail -1)
check "earlier fs: whole 8K dir block parsed" "${n:-0}" 150
# d)
inject_mkfs -n size=8192; populate; cycle; rm -rf "$MNT/dir1"; sync; sleep 2; sudo umount "$MNT"
sudo "$TOOL" -q -s -J -X -o "$OUT/d" "$DEV" > "$OUT/d.log" 2>&1
check "strict mode with multi-block dirs" "$(names "$OUT/d")" 300
[ $fail -eq 0 ] && echo "[f31] PASS" || exit 1
