#!/bin/bash
# TAG: evidence coverage
# tc_F22_evidence_paths.sh — deleted-file evidence beyond the inode.
#   a) mkfs.xfs over a populated fs (same geometry): files + paths come back
#      from the earlier filesystem's surviving metadata (prev1_*).
#   b) the same with a different AG count: geometry inferred.
#   c) rm then immediate shutdown: on-disk inodes still look live, the
#      committed unlink in the log must win.
#   d) no rmapbt, journal skipped: a deleted BTREE-format file is rebuilt
#      from its orphan BMBT leaf (C8, evidence "bmbt").
#   e) -A on an intact fs exports live files with their paths.
set -u
. "$(dirname "$0")/../../inject/inject_common.sh"
INJ_SIZE_MB=1024 inject_init f22
trap inject_done EXIT
fail=0
populate() {
	mkdir -p "$MNT/dir1/sub" "$MNT/dir2"
	for i in $(seq 1 40); do head -c $((i * 3001)) /dev/urandom > "$MNT/dir1/sub/f$i"; done
	for i in $(seq 1 20); do head -c $((i * 9999)) /dev/urandom > "$MNT/dir2/g$i"; done
	( cd "$MNT" && find . -type f -exec sha256sum {} + | sed 's| \./| |' ) > "$OUT/orig.sha"
	sync
}
grade() {  # grade <outdir> <label> <min-exact> [path-prefix]
	local o=$1 label=$2 min=$3 prefix=${4--}
	sudo python3 - "$OUT/orig.sha" "$o" "$min" "$prefix" "$label" <<'PY' || fail=1
import hashlib, json, os, sys
orig = {}
for l in open(sys.argv[1]):
    h, p = l.split(None, 1); orig[h] = p.strip()
o, need, prefix, label = sys.argv[2], int(sys.argv[3]), sys.argv[4], sys.argv[5]
# prefix "-": no path check; "prev1/~": only the file name must survive
# (mkfs overwrote the old top-level directory inodes)
m = json.load(open(o + "/manifest.json"))
exact = paths = 0
for e in m["entries"]:
    p = os.path.join(o, e["file"])
    if not os.path.isfile(p): continue
    h = hashlib.sha256(open(p, "rb").read()).hexdigest()
    if h in orig:
        exact += 1
        want = orig.pop(h); t = e.get("tree", "")
        if prefix.endswith("~"):
            ok = t.startswith("tree/" + prefix[:-1]) and t.endswith("/" + want.split("/")[-1])
        else:
            ok = t == "tree/" + prefix + want
        if ok: paths += 1
print("[f22] %s: exact %d paths %d (need %d)" % (label, exact, paths, need))
sys.exit(0 if exact >= need and (prefix == "-" or paths >= need) else 1)
PY
}
# a) reformat, same geometry
inject_mkfs -d agcount=4; populate; sudo umount "$MNT"
sudo mkfs.xfs -q -f -K -d agcount=4 "$DEV"
sudo "$TOOL" -o "$OUT/a" "$DEV" > "$OUT/a.log" 2>&1 || fail=1
grep -q "previous filesystem 1" "$OUT/a.log" || { echo "[f22] FAIL: no previous fs"; fail=1; }
grade "$OUT/a" "reformat same geometry" 60 "prev1/~"
# b) reformat with another AG count
inject_mkfs -d agcount=4; populate; sudo umount "$MNT"
sudo dd if="$DEV" of="$OUT/oldsb.bin" bs=512 count=1 status=none
OLD_AG=$(sudo xfs_db -r -c "sb 0" -c "p agblocks" "$DEV" | awk '{print $3}')
sudo mkfs.xfs -q -f -K -d agcount=7 "$DEV"
sudo "$TOOL" -q -o "$OUT/b" "$DEV" > "$OUT/b.log" 2>&1 || fail=1
grep -q "geometry from inode positions: 4 AGs x $OLD_AG blocks" "$OUT/b.log" || { echo "[f22] FAIL: geometry not inferred"; grep geometry "$OUT/b.log"; fail=1; }
grade "$OUT/b" "reformat other geometry" 60 "prev1/~"
# b2) the same, but an old secondary superblock survived (mkfs.xfs wipes
# them; other tools or an interrupted mkfs do not): it gives the geometry
sudo dd if="$OUT/oldsb.bin" of="$DEV" bs=4096 seek=$((OLD_AG * 3)) conv=notrunc status=none
sudo "$TOOL" -q -o "$OUT/b2" "$DEV" > "$OUT/b2.log" 2>&1 || fail=1
grep -q "geometry from old superblock" "$OUT/b2.log" || { echo "[f22] FAIL: old SB not used"; fail=1; }
grade "$OUT/b2" "reformat, old SB survives" 60 "prev1/~"
# c) rm + shutdown before the inodes are written back
inject_mkfs; populate
sudo xfs_freeze -f "$MNT"; sudo xfs_freeze -u "$MNT"
rm -rf "$MNT/dir1" "$MNT/dir2"
# -f: force the log first, so the unlinks are committed but the inodes
# on disk still carry their pre-delete (linked) state
sudo xfs_io -x -c "shutdown -f" "$MNT"; sleep 1
sudo umount "$MNT" || sudo umount -l "$MNT"
sudo "$TOOL" -q -o "$OUT/c" "$DEV" > "$OUT/c.log" 2>&1 || fail=1
grade "$OUT/c" "rm + shutdown -f" 60 ""
# c2) a fully sparse file (size, no extents) deleted: only the logged inode
#     core describes it; it must come back as an all-hole file of that size
inject_mkfs; truncate -s 4M "$MNT/sparse.pma"; ( cd "$MNT" && sha256sum sparse.pma ) > "$OUT/orig.sha"
sync; rm "$MNT/sparse.pma"; sync; sudo umount "$MNT"
sudo "$TOOL" -q -o "$OUT/c2" "$DEV" > "$OUT/c2.log" 2>&1 || fail=1
grade "$OUT/c2" "deleted fully sparse file" 1
# d) BTREE file, no rmapbt, no journal
inject_mkfs -m crc=1,rmapbt=0,reflink=0
# allocsize=4k: no speculative EOF preallocation, so the interleaved
# writes really fragment the file
sudo umount "$MNT"; sudo mount -o allocsize=4k "$DEV" "$MNT"
for k in $(seq 0 299); do
	python3 -c "import sys; sys.stdout.buffer.write(bytes([($k % 250) + 1]) * 4096)" |
		dd of="$MNT/frag" bs=4096 seek=$k conv=notrunc oflag=sync status=none
	dd if=/dev/urandom of="$MNT/pad$k" bs=4096 count=1 oflag=sync status=none
done
( cd "$MNT" && sha256sum frag ) > "$OUT/orig.sha"
fino=$(stat -c %i "$MNT/frag")
sudo umount "$MNT"
fmt=$(sudo xfs_db -r -c "inode $fino" -c "p core.format" "$DEV" 2>/dev/null | awk '{print $3}')
[ "$fmt" = 3 ] || { echo "[f22] FAIL: fixture: frag is not BTREE (format $fmt)"; fail=1; }
sudo mount "$DEV" "$MNT"
rm "$MNT/frag" "$MNT"/pad*; sync; sleep 1; sudo umount "$MNT"
sudo "$TOOL" -q -J -o "$OUT/d" "$DEV" > "$OUT/d.log" 2>&1 || fail=1
echo "[f22] frag inode format before delete: $fmt (3 = btree)"
grade "$OUT/d" "orphan BMBT rebuild" 1
grep -q '"evidence": "bmbt' "$OUT/d/manifest.json" || { echo "[f22] FAIL: no bmbt evidence"; fail=1; }
# e) salvage mode on an intact filesystem
inject_mkfs; populate; sudo umount "$MNT"
sudo "$TOOL" -q -A -o "$OUT/e" "$DEV" > "$OUT/e.log" 2>&1 || fail=1
grade "$OUT/e" "salvage -A" 60 ""
[ $fail -eq 0 ] && echo "[f22] PASS" || exit 1
