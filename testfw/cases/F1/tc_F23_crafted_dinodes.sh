#!/bin/bash
# TAG: g2 coverage
# tc_F23_crafted_dinodes.sh — G2 (Pass 7) on crafted stale dinode copies:
# LOCAL data, BTREE with a leaf root, BTREE with a level-1 root and an
# external BMBT leaf, an impossible size (rejected) and an out-of-device
# extent (recovered PARTIAL).  See inject/craft_dinodes.py.
set -u
. "$(dirname "$0")/../../inject/inject_common.sh"
INJ_SIZE_MB=512 inject_init f23
trap inject_done EXIT
inject_mkfs
INJ=$(cd "$(dirname "$0")/../../inject" && pwd)
echo template > "$MNT/t"; tino=$(stat -c %i "$MNT/t")
head -c 50000 /dev/urandom > "$MNT/home"; hino=$(stat -c %i "$MNT/home")
HSHA=$(sha256sum < "$MNT/home" | cut -c1-64)
sync; sudo umount "$MNT"
sudo python3 "$INJ/stale_copy.py" capture "$DEV" "$tino" "$OUT/tmpl.bin"
# an older kernel leaves a freed inode intact: delete "home", then put its
# pre-delete dinode back into the (now free) inobt slot
sudo python3 "$INJ/stale_copy.py" capture "$DEV" "$hino" "$OUT/home.bin"
sudo mount "$DEV" "$MNT"; rm "$MNT/home"; sync; sleep 1; sudo umount "$MNT"
read BS IS <<<"$(sudo xfs_db -r -c "sb 0" -c "p blocksize inodesize" "$DEV" | awk '{print $3}' | tr '\n' ' ')"
sudo python3 "$INJ/stale_copy.py" plant "$DEV" "$OUT/home.bin" - $(( (hino / (BS / IS)) * BS + (hino % (BS / IS)) * IS ))
sudo python3 "$INJ/craft_dinodes.py" "$DEV" "$OUT/tmpl.bin" "$OUT/expect.json" || exit 1
sudo "$TOOL" -J -X -o "$OUT/RECOVER" "$DEV" > "$OUT/run.log" 2>&1 || { echo "FAIL: rc"; exit 1; }
sudo python3 - "$OUT/RECOVER" "$OUT/expect.json" "$OUT/run.log" "$hino" "$HSHA" <<'PY'
import hashlib, json, os, sys
o, exp, log = sys.argv[1], json.load(open(sys.argv[2])), open(sys.argv[3]).read()
hino, hsha = int(sys.argv[4]), sys.argv[5]
ents = json.load(open(o + "/manifest.json"))["entries"]
def sha(e): return hashlib.sha256(open(os.path.join(o, e["file"]), "rb").read()).hexdigest()
# G2 home hit specifically ("_high"): C8 could otherwise rebuild the same file
# from stale RMAP records and hide a broken home-hit path.
home = [e for e in ents if e.get("ino") == hino and sha(e) == hsha and "_high" in e["file"]]
print("[f23] freed slot with intact dinode: %s" % ("exact" if home else "MISSING"))
gens = {str(e["generation"]): sha(e) for e in ents if e.get("ino") == 0x7ffffff5}
print("[f23] two incarnations:", "ok" if gens == exp["gens"] else gens)
m = {e.get("ino"): e for e in json.load(open(o + "/manifest.json"))["entries"]}
bad = 0
for k, want in exp.items():
    if not k.isdigit(): continue
    e = m.get(int(k))
    got = e and hashlib.sha256(open(os.path.join(o, e["file"]), "rb").read()).hexdigest()
    print("[f23] ino %x: %s" % (int(k), "exact" if got == want else "WRONG/MISSING"))
    bad |= got != want
p = m.get(exp["partial"])
if not p or p["status"] != "PARTIAL": print("[f23] FAIL: out-of-device extent not PARTIAL"); bad = 1
if exp["rejected"] in m or "rejected (size=" not in log:
    print("[f23] FAIL: oversized dinode not rejected"); bad = 1
bad |= not home or gens != exp["gens"]
print("[f23] PASS" if not bad else "[f23] FAIL"); sys.exit(bad)
PY
