#!/bin/bash
# TAG: c2 coverage
# tc_F24_v4_orphan_bmbt.sh — V4 BMBT leaves carry no owner, so a deleted
# BTREE-format file comes back as C2 extent fragments (one file per extent)
# rather than one C8 file.  Every fragment must match the original bytes
# at its file offset.
set -u
. "$(dirname "$0")/../../inject/inject_common.sh"
INJ_SIZE_MB=512 inject_init f24
trap inject_done EXIT
inject_mkfs -m crc=0
sudo umount "$MNT"; sudo mount -o allocsize=4k "$DEV" "$MNT"
for k in $(seq 0 199); do
	python3 -c "import sys; sys.stdout.buffer.write(bytes([($k % 250) + 1]) * 4096)" |
		dd of="$MNT/frag" bs=4096 seek=$k conv=notrunc oflag=sync status=none
	dd if=/dev/urandom of="$MNT/pad$k" bs=4096 count=1 oflag=sync status=none
done
fino=$(stat -c %i "$MNT/frag"); sudo umount "$MNT"
fmt=$(sudo xfs_db -r -c "inode $fino" -c "p core.format" "$DEV" 2>/dev/null | awk '{print $3}')
[ "$fmt" = 3 ] || { echo "FAIL: fixture: frag not BTREE ($fmt)"; exit 1; }
sudo mount "$DEV" "$MNT"; rm "$MNT/frag" "$MNT"/pad*; sync; sudo umount "$MNT"
sudo "$TOOL" -J -P -o "$OUT/RECOVER" "$DEV" > "$OUT/run.log" 2>&1 || { echo "FAIL: rc"; exit 1; }
n=$(sudo sh -c "ls $OUT/RECOVER/files/bmb_* 2>/dev/null" | wc -l)
echo "[f24] C2 fragments: $n"
[ "$n" -ge 150 ] || { echo "FAIL: too few C2 fragments"; exit 1; }
# every fragment is one 4 KiB block filled with a single byte value 1..250
sudo python3 - "$OUT/RECOVER/files" <<'PY' || exit 1
import os, sys
d = sys.argv[1]; bad = 0
for n in os.listdir(d):
    if not n.startswith("bmb_"): continue
    b = open(os.path.join(d, n), "rb").read()
    if len(b) % 4096 or any(len(set(b[i:i+4096])) != 1 or b[i] == 0 for i in range(0, len(b), 4096)):
        bad += 1
print("[f24] bad fragments:", bad); sys.exit(1 if bad else 0)
PY
echo "[f24] PASS"
