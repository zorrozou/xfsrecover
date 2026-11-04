#!/bin/bash
# tc_G4_v3.sh — vdb3 G4 test with G4 unlimited cap + multi-fingerprint
# fingerprints: first 4K, last 4K, middle 4K of each test file
# audit reports MATCH (full sha256) or PARTIAL (any fp hit)

set -eu
DEV=${DEV_BIG:-/dev/vdb3}
# Honor ALLOWED_DEVS if the operator set it (portable to arbitrary devices,
# e.g. /dev/vdc1 on a host without vdb3); otherwise fall back to the
# historical vdb1-5 / loopN allowlist.
_dev_ok=0
if [ -n "${ALLOWED_DEVS:-}" ]; then
    for _d in $ALLOWED_DEVS; do [ "$_d" = "$DEV" ] && _dev_ok=1; done
else
    [[ "$DEV" =~ ^/dev/vdb[1-5]$ ]] && _dev_ok=1
    [[ "$DEV" =~ ^/dev/loop[0-9]+$ ]] && _dev_ok=1
fi
[ "$_dev_ok" = 1 ] || { echo "device $DEV not allowed (ALLOWED_DEVS=${ALLOWED_DEVS:-<unset>})"; exit 99; }

MNT=${TARGET_MNT:-/mnt/test_vdb3}
# Needs room for 2 x 4 GiB + 2 x 1 GiB files plus sparse/fragmented sets.
need=$((16 * 1024 * 1024 * 1024))
have=$(sudo blockdev --getsize64 "$DEV" 2>/dev/null || echo 0)
[ "$have" -ge "$need" ] || { echo "SKIP: $DEV is $have bytes, need >= $need"; exit 77; }
WORK_BASE=${WORK:-/mnt/work}
WORK=$WORK_BASE/recover_out/vdb3-G4f-v3
TS=$(date +%Y%m%d_%H%M%S)
LOG=$WORK/run.$TS.log
MANIFEST=$WORK/orig_manifest.txt
FP=$WORK/fingerprints.txt

sudo umount -l "$MNT" 2>/dev/null || true
sudo rm -rf "$WORK"
sudo mkdir -p "$WORK" "$MNT"
sudo chmod 777 "$WORK"
sudo touch "$LOG" "$MANIFEST" "$FP"
sudo chmod 666 "$LOG" "$MANIFEST" "$FP"

echo "[$(date +%T)] PHASE 1: mkfs" | tee -a "$LOG"
sudo wipefs -a "$DEV" >/dev/null 2>&1 || true
sudo mkfs.xfs -f "$DEV" 2>&1 | sudo tee -a "$LOG" >/dev/null
sudo mount "$DEV" "$MNT"
sudo install -d -m 1777 "$MNT/dense" "$MNT/sparse" "$MNT/fragmented"

# Helper: capture file + multi-fingerprint
record_orig() {
    local path="$1" tier="$2" ftype="$3"
    local ino size sha
    ino=$(stat -c %i "$path")
    size=$(stat -c %s "$path")
    sha=$(sha256sum "$path" | awk '{print $1}')
    echo -e "$ino\t$size\t$sha\t$tier\t$ftype\t$path" | sudo tee -a "$MANIFEST" >/dev/null

    # Multi-fingerprint: first-4K, last-4K, middle-4K (skipping when too small)
    # Each fp line: ino  position  size  fp_sha1  full_sha256  path
    local fp_first fp_last fp_mid
    fp_first=$(sudo head -c 4096 "$path" | sha1sum | awk '{print $1}')
    echo -e "$ino\tfirst\t$size\t$fp_first\t$sha\t$path" | sudo tee -a "$FP" >/dev/null

    if [[ "$size" -gt 8192 ]]; then
        # Last 4K (read from offset size-4096)
        fp_last=$(sudo dd if="$path" bs=4096 skip=$(((size-1)/4096)) count=1 status=none | head -c 4096 | sha1sum | awk '{print $1}')
        echo -e "$ino\tlast\t$size\t$fp_last\t$sha\t$path" | sudo tee -a "$FP" >/dev/null
    fi

    if [[ "$size" -gt 12288 ]]; then
        # Middle 4K (offset size/2 aligned to 4K)
        local mid_off=$((((size/2)/4096)*4096))
        fp_mid=$(sudo dd if="$path" bs=4096 skip=$((mid_off/4096)) count=1 status=none | head -c 4096 | sha1sum | awk '{print $1}')
        echo -e "$ino\tmid\t$size\t$fp_mid\t$sha\t$path" | sudo tee -a "$FP" >/dev/null
    fi
}

echo "[$(date +%T)] PHASE 2: write + fsync each file" | tee -a "$LOG"

TIER_KEYS=(T0_64B T1_1K T2_4K T3_64K T4_1M T5_16M T6_256M T7_1G T8_4G)
TIER_BYTES=(64 1024 4096 65536 1048576 16777216 268435456 1073741824 4294967296)

for i in 0 1 2 3 4 5 6 7 8; do
    tier=${TIER_KEYS[$i]}
    sz=${TIER_BYTES[$i]}
    for rep in 1 2; do
        f="$MNT/dense/${tier}_r${rep}.bin"
        if [[ "$sz" -le $((1024*1024)) ]]; then
            sudo dd if=/dev/urandom of="$f" bs=$sz count=1 status=none 2>/dev/null
            sudo truncate -s "$sz" "$f"
        elif [[ "$sz" -le $((256*1024*1024)) ]]; then
            sudo dd if=/dev/urandom of="$f" bs=1M count=$((sz/1048576)) status=none
        else
            sudo dd if=/dev/urandom of="$f" bs=64M count=$((sz/(64*1048576))) status=none 2>/dev/null
        fi
        sudo xfs_io -c fsync "$f"
        record_orig "$f" "$tier" "dense"
    done
done

f="$MNT/sparse/sparse_1G_2x1K.bin"
sudo dd if=/dev/urandom of="$f" bs=1024 count=1 status=none
sudo truncate -s 1G "$f"
sudo dd if=/dev/urandom of="$f" bs=1024 seek=$((1024*1024-1)) count=1 conv=notrunc status=none
sudo xfs_io -c fsync "$f"
record_orig "$f" "T_SPARSE_1G" "sparse"

f="$MNT/sparse/sparse_10G_8x1M.bin"
sudo truncate -s 10G "$f"
for j in 0 1 2 3 4 5 6 7; do
    sudo dd if=/dev/urandom of="$f" bs=1M seek=$((j*1280)) count=1 conv=notrunc status=none
done
sudo xfs_io -c fsync "$f"
record_orig "$f" "T_SPARSE_10G" "sparse"

# Fragmented
echo "[$(date +%T)] creating fragmentation" | tee -a "$LOG"
for round in 1 2 3 4; do
    for i in 0 1 2 3; do
        sudo dd if=/dev/urandom of="$MNT/fragmented/inter_${i}.dat" bs=1M count=128 oflag=append status=none 2>/dev/null
    done
done
sudo sync
for i in 0 1 2 3; do
    sudo xfs_io -c fsync "$MNT/fragmented/inter_${i}.dat"
    record_orig "$MNT/fragmented/inter_${i}.dat" "T_FRAG_512M" "fragmented"
done

echo "[$(date +%T)] manifest entries: $(wc -l < $MANIFEST)" | tee -a "$LOG"
echo "[$(date +%T)] fingerprint entries: $(wc -l < $FP)" | tee -a "$LOG"

# Phase 3: rm + clean umount
echo "[$(date +%T)] PHASE 3: rm + clean umount" | tee -a "$LOG"
while IFS=$'\t' read -r ino size sha tier ftype path; do
    sudo rm -f "$path"
done < "$MANIFEST"
sudo sync
sudo umount "$MNT"

# Phase 4: xfsrecover
echo "[$(date +%T)] PHASE 4: xfsrecover (G4 unlimited)" | tee -a "$LOG"
sudo "${TOOL:-$WORK_BASE/xfs_recover/build/db/xfsrecover}" -q -r -s -P -o "$WORK/RECOVER" "$DEV" 2>&1 | sudo tee -a "$LOG" | tail -25

# Phase 5: audit with multi-fp
echo "[$(date +%T)] PHASE 5: audit" | tee -a "$LOG"
AUDIT_PY=${AUDIT_PY:-$(dirname "$0")/audit_multifp.py}
sudo python3 "$AUDIT_PY" "$FP" "$WORK/RECOVER/raw" "$WORK/audit.tsv" 2>&1 | tee -a "$LOG"

# The audit above looks only at raw/ (G4 segments).  Deleted files are
# recovered whole through the journal (C4) into files/ first, and G4 skips
# the blocks they claimed, so grade files/ by full SHA-256 as well.
ok=$(sudo python3 - "$MANIFEST" "$WORK/RECOVER" <<'PY'
import hashlib, json, os, sys
want = [l.rstrip("\n").split("\t") for l in open(sys.argv[1])]
got = set()
for e in json.load(open(sys.argv[2] + "/manifest.json"))["entries"]:
    p = os.path.join(sys.argv[2], e["file"])
    if e["file"].startswith("files/") and os.path.isfile(p) and e.get("status") != "PARTIAL":
        h = hashlib.sha256()
        with open(p, "rb") as f:
            for c in iter(lambda: f.read(1 << 24), b""):
                h.update(c)
        got.add(h.hexdigest())
print(sum(w[2] in got for w in want), len(want))
PY
)
echo "[$(date +%T)] files/ exact (full SHA-256): $ok" | tee -a "$LOG"
echo "[$(date +%T)] DONE" | tee -a "$LOG"
echo "Manifest:    $MANIFEST"
echo "Fingerprints: $FP"
echo "Audit:       $WORK/audit.tsv"
echo "Log:         $LOG"
set -- $ok
[ "$1" = "$2" ] || { echo "FAIL: files/ exact $1 of $2"; exit 1; }
