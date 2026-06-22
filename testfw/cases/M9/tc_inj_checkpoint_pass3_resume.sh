#!/bin/bash
# tc_inj_checkpoint_pass3_resume.sh — D7: finer-grained Pass 3 resume
#
# Coverage target: recover_correlate.c recover_checkpoint_progress +
# write_checkpoint (pass3_ag field) + recover_checkpoint_load parsing it,
# and recover_scan.c pass3_free_space resuming at cp_pass3_ag.
#
# Inject a .checkpoint recording a mid-Pass-3 crash (passes_done=0,
# pass3_ag=1 — AG 0 done, AG 1+ remaining) on a 2-AG image.  Run recovery
# and assert it resumes Pass 3 at AG 1 (the "resuming at AG 1" message).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_d7
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1 -d agcount=2

echo seed > "$MNT/seed"
sync
sudo umount "$MNT"

OUT=/mnt/work/recover_out/inj_d7
sudo rm -rf "$OUT"; mkdir -p "$OUT/RECOVER"

# Craft a .checkpoint as if recovery crashed mid-Pass-3 after AG 0:
# passes_done=0 (no pass complete), pass3_ag=1 (next AG to process).
sudo tee "$OUT/RECOVER/.checkpoint" >/dev/null <<EOF
{"version":1,"device":"$DEV","passes_done":0,"pass3_ag":1,"start_time":0,"timestamp":0}
EOF
echo "[inj] crafted .checkpoint: passes_done=0 pass3_ag=1"

# Run recovery WITHOUT -N (checkpoint enabled).  It should load the
# checkpoint and resume Pass 3 at AG 1.
LOG=$(cd "$OUT" && sudo "$TOOL" -q -r -P -X -o "$OUT/RECOVER" "$DEV" 2>&1) || true
echo "$LOG" | grep -q "resuming at AG 1" || \
	{ echo "FAIL: did not resume Pass 3 at AG 1"; echo "$LOG" | tail -10; exit 1; }
echo "[inj] Pass 3 resumed at AG 1 (mid-pass checkpoint honored)"

echo "[inj] PASS: D7 finer-grained Pass 3 resume works"
