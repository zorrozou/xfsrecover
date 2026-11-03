#!/bin/bash
# TAG: realtime
# tc_F32_realtime.sh — deleted files on a real realtime subvolume.
# Without -T the tool must say so and exit 2 (incomplete); with -T every
# file comes back byte-exact with its path.
set -u
W=${XFSR_BASE:-/tmp}/f32; TOOL=${TOOL:?}
sudo rm -rf "$W"; mkdir -p "$W/m"; cd "$W"
truncate -s 1G data.img; truncate -s 1G rt.img
D=$(sudo losetup -f --show data.img); R=$(sudo losetup -f --show rt.img)
trap 'sudo umount "$W/m" 2>/dev/null; sudo losetup -d "$D" "$R" 2>/dev/null' EXIT
sudo mkfs.xfs -q -f -m rmapbt=0,reflink=0 -r rtdev="$R" "$D"
sudo mount -o rtdev="$R" "$D" m; sudo chmod 777 m; mkdir m/rt
sudo xfs_io -c "chattr +t" m/rt
for i in $(seq 1 40); do head -c $((i * 13001)) /dev/urandom > m/rt/f$i; done
( cd m && sha256sum rt/* ) > orig.sha
sync; rm -rf m/rt; sync; sleep 3; sudo umount m
fail=0
sudo "$TOOL" -q -o out1 "$D" > run1.log 2>&1; rc=$?
[ $rc -eq 2 ] && grep -q "rerun with -T" run1.log || { echo "[f32] FAIL: no -T: rc=$rc"; fail=1; }
sudo "$TOOL" -q -T "$R" -o out2 "$D" > run2.log 2>&1 || { echo "[f32] FAIL: rc with -T"; fail=1; }
n=$(sudo python3 - orig.sha out2 <<'PY'
import hashlib, json, os, sys
w = {l.split()[0]: l.split()[1] for l in open(sys.argv[1])}
g = set(); p = 0
for e in json.load(open(sys.argv[2] + "/manifest.json"))["entries"]:
    f = os.path.join(sys.argv[2], e["file"])
    if os.path.isfile(f):
        h = hashlib.sha256(open(f, "rb").read()).hexdigest()
        if h in w and h not in g: g.add(h); p += e.get("tree") == "tree/" + w[h]
print(len(g), p)
PY
)
echo "[f32] with -T: exact/paths $n (of 40)"
[ "$n" = "40 40" ] || fail=1
[ $fail -eq 0 ] && echo "[f32] PASS" || exit 1
