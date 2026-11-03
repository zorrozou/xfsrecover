#!/bin/bash
# tc_inj_cli_flags.sh — cover init.c option-parsing branches
#
# Coverage target: db/init.c lines 98-132, 244-245 — the option loop and
# error paths.  tc_M80_cli covers -h/--version/unknown/missing-device; this
# case covers the rest: -F (force past bad SB magic), -M (quota, no-arg,
# invalid), -o (no-arg), and a full-flags run that sets every flag bit.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_cli
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1
echo seed > "$MNT/seed"
sync
sudo umount "$MNT"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}

# --- -M / -o missing-argument and invalid-value error paths (exit 2) ---
for args in "-M" "-o" "-M 0" "-M abc"; do
	rc=0
	"$TOOL" $args "$DEV" >/dev/null 2>&1 || rc=$?
	[ "$rc" -eq 2 ] || { echo "FAIL: '$args' expected rc=2 got $rc"; exit 1; }
done
echo "[cli] -M/-o arg-validation paths rc=2 ✓"

# --- -F forces past a bad superblock magic ---
# Corrupt the SB magic (first 4 bytes).  Without -F the tool exits; with
# -F it proceeds past the SB-magic check.
sudo python3 - "$DEV" <<'PY'
import sys
with open(sys.argv[1],"r+b") as f:
    f.seek(0); b=f.read(4); f.seek(0); f.write(bytes([b[0]^0xff,b[1],b[2],b[3]])); f.flush()
PY
# Restore after the -F test so later runs see a valid SB.
restore_sb() {
	sudo python3 - "$DEV" <<'PY'
import sys
with open(sys.argv[1],"r+b") as f:
    f.seek(0); b=f.read(4); f.seek(0); f.write(bytes([b[0]^0xff,b[1],b[2],b[3]])); f.flush()
PY
}

# A corrupt primary alone is handled through the backup SBs; save and then
# destroy every SB copy so the -F gate itself is exercised.
SBSAVE=${XFSR_BASE:-/mnt/work}/inj_cli_sbsave
sudo python3 - "$DEV" "$SBSAVE" save <<'PY'
import struct, sys, json
dev, save = sys.argv[1], sys.argv[2]
with open(dev, "rb") as f:
    sb = f.read(512)
bs, agb, agc = struct.unpack_from(">I", sb, 4)[0], struct.unpack_from(">I", sb, 84)[0], struct.unpack_from(">I", sb, 88)[0]
json.dump([a * agb * bs for a in range(agc)], open(save, "w"))
PY
inj_zero_all_sbs "$DEV"
restore_sb() {
	sudo python3 - "$DEV" "$SBSAVE" <<'PY'
import sys, json
dev, save = sys.argv[1], sys.argv[2]
with open(dev, "r+b") as f:
    for off in json.load(open(save)):
        f.seek(off); f.write(b"XFSB")
PY
}
rc=0
noforce_err=$(sudo "$TOOL" -q -r -P -X -o "$OUT/RECOVER_noforce" "$DEV" 2>&1 >/dev/null) || rc=$?
echo "[cli] bad-SB without -F rc=$rc"
echo "$noforce_err" | grep -q "Use -F to force" || \
	{ echo "FAIL: no-force run did not hint -F"; echo "$noforce_err" | head -3; restore_sb; exit 1; }

OUT2=${XFSR_BASE:-/mnt/work}/recover_out/inj_cli_force
sudo rm -rf "$OUT2"; mkdir -p "$OUT2"
rc=0
force_err=$(sudo "$TOOL" -q -F -r -P -X -o "$OUT2/RECOVER" "$DEV" 2>&1 >/dev/null) || rc=$?
echo "[cli] bad-SB with -F rc=$rc"
# -F bypasses the SB-magic exit gate (no "Use -F to force" hint).  The run
# proceeds to libxfs_mount, which may still fail (rc=1) on the corrupt SB —
# that's fine; the force branch itself is what we're covering.
echo "$force_err" | grep -q "Use -F to force" && \
	{ echo "FAIL: -F run still printed the -F hint (force branch not taken)"; restore_sb; exit 1; }
restore_sb
echo "[cli] -F force branch taken (no -F hint) ✓"

# --- Full-flags run: every flag bit set, valid image, rc 0 ---
OUT3=${XFSR_BASE:-/mnt/work}/recover_out/inj_cli_flags
sudo rm -rf "$OUT3"; mkdir -p "$OUT3"
rc=0
sudo "$TOOL" -q -r -s -J -R -P -X -N -M 16 -o "$OUT3/RECOVER" "$DEV" >/dev/null 2>&1 || rc=$?
echo "[cli] full-flags rc=$rc"
[ "$rc" -eq 0 ] || { echo "FAIL: full-flags run rc=$rc"; exit 1; }
echo "[cli] all flags (-r -s -J -R -P -X -N -M) accepted ✓"

echo "[cli] PASS: init.c option-parsing branches covered"
