#!/bin/bash
# TAG: corruption
# tc_F28_inobt_destroyed.sh — every inobt root (and, in a second round,
# every AGI) destroyed; no rmapbt; journal skipped.  The inode clusters
# must be found by scanning the AGs, and -A must export all files with
# their original paths.
set -u
. "$(dirname "$0")/../../inject/inject_common.sh"
INJ_SIZE_MB=1024 inject_init f28
trap inject_done EXIT
fail=0
for what in inobt agi aghdr; do
	inject_mkfs -m rmapbt=0,reflink=0
	mkdir -p "$MNT/a/b"; for i in $(seq 1 200); do head -c $((i * 701)) /dev/urandom > "$MNT/a/b/f$i"; done
	( cd "$MNT" && find . -type f -exec sha256sum {} + | sed 's| \./| |' ) > "$OUT/orig.sha"
	sudo umount "$MNT"
	read agc agb <<<"$(sudo xfs_db -r -c "sb 0" -c "p agcount agblocks" "$DEV" | awk '{print $3}' | tr '\n' ' ')"
	for ((ag = 0; ag < agc; ag++)); do
		if [ $what = inobt ]; then
			r=$(sudo xfs_db -r -c "agi $ag" -c "p root" "$DEV" | awk '{print $3}')
			sudo dd if=/dev/zero of="$DEV" bs=4096 seek=$((ag * agb + r)) count=1 conv=notrunc status=none
		elif [ $what = agi ]; then
			sudo dd if=/dev/zero of="$DEV" bs=512 seek=$((ag * agb * 8 + 2)) count=1 conv=notrunc status=none
		else    # AGF + AGI + AGFL: unmountable; must work WITHOUT -A
			sudo dd if=/dev/zero of="$DEV" bs=512 seek=$((ag * agb * 8 + 1)) count=3 conv=notrunc status=none
		fi
	done
	A=-A; [ $what = aghdr ] && A=
	sudo "$TOOL" -q $A -J -o "$OUT/$what" "$DEV" > "$OUT/$what.log" 2>&1 || { echo "FAIL: rc"; fail=1; }
	grep -q "inode btree damaged; scanning" "$OUT/$what.log" || { echo "[f28] FAIL: no AG scan"; fail=1; }
	sudo python3 - "$OUT/orig.sha" "$OUT/$what" "$what" <<'PY' || fail=1
import hashlib, json, os, sys
orig = {}
for l in open(sys.argv[1]):
    h, p = l.split(None, 1); orig[h] = p.strip()
o = sys.argv[2]; got = set(); paths = 0
for e in json.load(open(o + "/manifest.json"))["entries"]:
    p = os.path.join(o, e["file"])
    if os.path.isfile(p):
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        if h in orig and h not in got:
            got.add(h); paths += e.get("tree") == "tree/" + orig[h]
print("[f28] %s destroyed: exact %d/%d paths %d" % (sys.argv[3], len(got), len(orig), paths))
sys.exit(0 if len(got) == len(orig) == paths else 1)
PY
done
[ $fail -eq 0 ] && echo "[f28] PASS" || exit 1
