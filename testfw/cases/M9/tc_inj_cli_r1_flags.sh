#!/bin/bash
# tc_inj_cli_r1_flags.sh — cover R1/D4 init.c option branches
#
# Coverage target: the -T / -a / -b / -i parsing and validation in init.c
# (added by D4 realtime and R1 raw-mode geometry overrides), plus the
# build_raw_sb override path.  tc_inj_cli_flags covers -M/-o/-F/full-flags
# but not these.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
IMG=${XFSR_BASE:-/mnt/work}/inj_cli_r1.img
sudo rm -f "$IMG"; truncate -s 512M "$IMG"
LO=$(sudo losetup -f --show "$IMG")
sudo mkfs.xfs -f "$LO" >/dev/null 2>&1

pass=0; fail=0
check() { if [ "$1" = "$2" ]; then echo "[cli] PASS: $3"; pass=$((pass+1)); else echo "[cli] FAIL: $3 ($1 != $2)"; fail=$((fail+1)); fi; }

# --- missing-argument error paths (exit 2) ---
for args in "-T" "-a" "-b" "-i"; do
	rc=0; sudo "$TOOL" $args "$LO" >/dev/null 2>&1 || rc=$?
	check 2 $rc "missing-arg '$args' → rc=2"
done

# --- invalid-value error paths (exit 2) ---
for args in "-a 0" "-a abc" "-b 1000" "-b 3000" "-i 100" "-i 3000"; do
	rc=0; sudo "$TOOL" $args "$LO" >/dev/null 2>&1 || rc=$?
	check 2 $rc "invalid '$args' → rc=2"
done

# --- valid -a/-b/-i with -F on a bad-SB image → raw mode, rc=0 ---
sudo dd if=/dev/zero of="$LO" bs=1 count=4 conv=notrunc 2>/dev/null
OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_cli_r1; sudo rm -rf "$OUT"; mkdir -p "$OUT"
rc=0
sudo "$TOOL" -q -F -a 1 -b 4096 -i 256 -o "$OUT/RECOVER" "$LO" >/dev/null 2>&1 || rc=$?
check 0 $rc "raw mode -F -a 1 -b 4096 -i 256 → rc=0"

# --- -T with a non-existent rtdev → open failure exit 1 ---
rc=0
sudo "$TOOL" -q -T /dev/nonexistent-rt "$LO" >/dev/null 2>&1 || rc=$?
check 1 $rc "-T nonexistent rtdev → rc!=0"

sudo losetup -d "$LO" 2>/dev/null || true
sudo rm -f "$IMG"
echo "[cli] r1-flags: $pass passed, $fail failed"
[ "$fail" -eq 0 ] || exit 1
echo "[cli] PASS: R1/D4 -T/-a/-b/-i option branches covered"
