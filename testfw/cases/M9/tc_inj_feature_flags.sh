#!/bin/bash
# tc_inj_feature_flags.sh — R4 cross-kernel feature-flag detection
#
# Coverage target: recover_report_features() in init.c.  The vendored libxfs
# predates several modern on-disk features (NREXT64/INOBTCNT/PROJID32/
# NEEDSREPAIR/BIGTIME).  The tool must (a) decode the known-modern ones and
# NOT warn on them, (b) WARN on truly-unknown bits (fs from a newer kernel,
# e.g. parent-ptr / metadata-directory), and (c) keep running (rc=0) instead
# of crashing on either.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
IMG=${XFSR_BASE:-/mnt/work}/inj_feat.img
sudo rm -f "$IMG"; truncate -s 1G "$IMG"
LO=$(sudo losetup -f --show "$IMG")

pass=0; fail=0
check() { if [ "$1" = "$2" ]; then echo "[inj] PASS: $3"; pass=$((pass+1)); else echo "[inj] FAIL: $3 ($1 != $2)"; fail=$((fail+1)); fi; }

# 1. Default modern fs (NREXT64+INOBTCNT+NEEDSREPAIR): feature line printed,
#    NO "unknown" warning, rc=0.
sudo mkfs.xfs -f "$LO" >/dev/null 2>&1
log=$(sudo "$TOOL" -q -N -P -X "$LO" 2>&1)
echo "$log" | grep -q "^SB features:" && check 1 1 "default fs: feature report printed" || check 0 1 "default fs: feature report printed"
echo "$log" | grep -q "NREXT64" && check 1 1 "default fs: NREXT64 decoded" || check 0 1 "default fs: NREXT64 decoded"
echo "$log" | grep -q "WARNING: unknown" && check 0 1 "default fs: no unknown-feature warning" || check 1 1 "default fs: no unknown-feature warning"

# 2. Set a truly-unknown incompat bit (bit 31) via xfs_db: tool must WARN and
#    still exit 0 (graceful degrade, no crash).  NEEDSREPAIR (0x10) is a known
#    bit and must be reported as damage, not as unknown.
sudo mkfs.xfs -f "$LO" >/dev/null 2>&1
# xfs_db's write verifier rejects unknown bits: patch the primary SB and
# recompute its CRC directly (sb_features_incompat @216, sb_crc @224).
sudo env INJ_PYDIR="$(cd "$(dirname "$0")/../../inject" && pwd)" python3 - "$LO" <<'PY'
import os, sys, struct
sys.dont_write_bytecode = True; sys.path.insert(0, os.environ["INJ_PYDIR"]); from xfs_crc import fix_crc
with open(sys.argv[1], "r+b") as f:
    sb = bytearray(f.read(512))
    v = struct.unpack_from(">I", sb, 216)[0] | 0x80000010
    struct.pack_into(">I", sb, 216, v)
    fix_crc(sb, 224)
    f.seek(0); f.write(sb)
PY
sudo rm -rf ${XFSR_BASE:-/mnt/work}/recover_out/inj_feat; mkdir -p ${XFSR_BASE:-/mnt/work}/recover_out/inj_feat
sudo rm -f ${XFSR_BASE:-/mnt/work}/feat_unknown.log
sudo "$TOOL" -q -N -P -X -o ${XFSR_BASE:-/mnt/work}/recover_out/inj_feat/RECOVER "$LO" > ${XFSR_BASE:-/mnt/work}/feat_unknown.log 2>&1
rc=$?
log=$(cat ${XFSR_BASE:-/mnt/work}/feat_unknown.log)
check 0 $rc "unknown-incompat fs: tool exits cleanly (rc=0)"
echo "$log" | grep -q "WARNING: unknown incompat bits 0x80000000" && check 1 1 "unknown-incompat fs: warning printed" || check 0 1 "unknown-incompat fs: warning printed"
echo "$log" | grep -q "NEEDSREPAIR set" && check 1 1 "NEEDSREPAIR reported as damage" || check 0 1 "NEEDSREPAIR reported as damage"

sudo losetup -d "$LO" 2>/dev/null || true
sudo rm -f "$IMG"
echo "[inj] feature-flags: $pass passed, $fail failed"
[ "$fail" -eq 0 ] || exit 1
echo "[inj] PASS: R4 cross-kernel feature-flag detection"
