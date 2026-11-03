#!/bin/bash
# TAG: cli coverage
# tc_F21_cli_safety.sh — argument errors, output-directory safety checks,
# raw mode with explicit geometry, and quota truncation.
set -u
. "$(dirname "$0")/../../inject/inject_common.sh"
INJ_SIZE_MB=512 inject_init f21
trap inject_done EXIT
inject_mkfs
head -c 3000000 /dev/urandom > "$MNT/big"; sync; rm "$MNT/big"; sync
sudo umount "$MNT"
fail=0
expect() {  # expect <rc> <description> -- command...
	local want=$1 what=$2; shift 3
	"$@" >/dev/null 2>&1; local rc=$?
	[ $rc -eq "$want" ] && echo "[f21] ok: $what (rc=$rc)" || { echo "[f21] FAIL: $what rc=$rc want $want"; fail=1; }
}
T=$TOOL
expect 1 "no arguments"      -- "$T"
expect 0 "-h"                -- "$T" -h
expect 0 "--help"            -- "$T" --help
expect 0 "-V"                -- "$T" -V
expect 2 "unknown option"    -- "$T" -Z "$DEV"
expect 2 "two devices"       -- "$T" "$DEV" "$DEV"
for o in -o -M -T -a -b -i; do expect 2 "$o without value" -- "$T" $o; done
expect 2 "-M zero"           -- "$T" -M 0 "$DEV"
expect 2 "-M garbage"        -- "$T" -M 12x "$DEV"
expect 2 "-b not power of 2" -- "$T" -b 3000 "$DEV"
expect 2 "-i too small"      -- "$T" -i 128 "$DEV"
expect 2 "-a zero"           -- "$T" -a 0 "$DEV"
expect 1 "missing device"    -- sudo "$T" -q -o "$OUT/x" /nonexistent/dev
expect 1 "missing rt device" -- sudo "$T" -q -T /nonexistent/rt -o "$OUT/x2" "$DEV"
# output safety
sudo mkdir -p "$OUT/s1"; sudo ln -sfn /tmp "$OUT/s1/files"
expect 1 "tool subdir is a symlink" -- sudo "$T" -q -o "$OUT/s1" "$DEV"
IMG2=$OUT/s2/inner.img; sudo mkdir -p "$OUT/s2"; sudo cp --sparse=always "$INJ_IMG" "$IMG2"
expect 1 "source image inside output" -- sudo "$T" -q -o "$OUT/s2" "$IMG2"
sudo mount -o ro "$DEV" "$MNT"
expect 1 "output on the source device" -- sudo "$T" -q -o "$MNT/out" "$DEV"
sudo umount "$MNT"
# quota: the deleted 3 MB file is cut at 1 MiB and marked partial
expect 0 "quota run" -- sudo "$T" -q -J -M 1 -o "$OUT/q" "$DEV"
sudo python3 - "$OUT/q" <<'PY' || fail=1
import json, sys
m = json.load(open(sys.argv[1] + "/manifest.json"))
assert m["stats"]["bytes_recovered"] <= 1 << 20, m["stats"]
assert any(e["status"] == "PARTIAL" for e in m["entries"]), "no PARTIAL entry"
print("[f21] ok: quota respected, partial marked")
PY
# discarded free space is reported (mkfs with discard on a loop device
# punches holes: everything reads as zero)
d2=$OUT/disc.img; truncate -s 512M "$d2"; L2=$(sudo losetup -f --show "$d2")
sudo mkfs.xfs -q -f "$L2"; sudo mount "$L2" "$MNT"; sudo chmod 777 "$MNT"
head -c 5000000 /dev/urandom > "$MNT/x"; sync; sudo umount "$MNT"; sudo mkfs.xfs -q -f "$L2"
sudo "$T" -q -o "$OUT/disc" "$L2" > "$OUT/disc.log" 2>&1
grep -q "was discarded" "$OUT/disc.log" && echo "[f21] ok: discard reported" || { echo "[f21] FAIL: no discard note"; fail=1; }
sudo losetup -d "$L2"
# raw mode with explicit geometry once every superblock is gone
inj_zero_all_sbs "$DEV"
expect 1 "all SBs gone, no -F" -- sudo "$T" -q -o "$OUT/r0" "$DEV"
expect 0 "-F with -a/-b/-i"   -- sudo "$T" -q -F -a 4 -b 4096 -i 512 -o "$OUT/r1" "$DEV"
expect 1 "-F with impossible geometry" -- sudo "$T" -q -F -a 999999999 -o "$OUT/r2" "$DEV"
[ $fail -eq 0 ] && echo "[f21] PASS" || exit 1
