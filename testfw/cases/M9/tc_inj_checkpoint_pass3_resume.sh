#!/bin/bash
# tc_inj_checkpoint_pass3_resume.sh — a stale/foreign .checkpoint must never
# cause skipped work.  The V1 checkpoint holds only progress bits (no
# manifest, claims or indexes), so the tool restarts the scan and the result
# equals a clean run; the checkpoint is removed after success.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_d7
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1 -d agcount=2

head -c 200000 /dev/urandom > "$MNT/victim"
want=$(sha256sum < "$MNT/victim" | cut -c1-64)
sync; rm "$MNT/victim"; sync
sudo umount "$MNT"

OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_d7
sudo rm -rf "$OUT"; mkdir -p "$OUT/RECOVER" "$OUT/CLEAN"
sudo tee "$OUT/RECOVER/.checkpoint" >/dev/null <<EOF2
{"version":1,"device":"$DEV","passes_done":510,"pass3_ag":1,"start_time":0,"timestamp":0}
EOF2
LOG=$(sudo "$TOOL" -q -o "$OUT/RECOVER" "$DEV" 2>&1) || { echo "FAIL: rc"; exit 1; }
echo "$LOG" | grep -q "restarting scan to rebuild recovery state" || \
	{ echo "FAIL: checkpoint not reported"; echo "$LOG" | tail; exit 1; }
sudo test ! -e "$OUT/RECOVER/.checkpoint" || { echo "FAIL: checkpoint left behind"; exit 1; }
sudo "$TOOL" -q -N -o "$OUT/CLEAN" "$DEV" >/dev/null 2>&1
a=$(cd "$OUT/RECOVER/files" && sudo sha256sum * | sort)
b=$(cd "$OUT/CLEAN/files" && sudo sha256sum * | sort)
[ "$a" = "$b" ] || { echo "FAIL: restarted run differs from clean run"; exit 1; }
echo "$a" | grep -q "$want" || { echo "FAIL: deleted file not recovered"; exit 1; }
echo "[inj] PASS: stale checkpoint triggers a full, identical rescan"
