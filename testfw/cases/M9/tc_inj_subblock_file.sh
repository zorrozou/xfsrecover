#!/bin/bash
# tc_inj_subblock_file.sh — D2: sub-block (tiny) file recovery
#
# Coverage target: recover_output_inode sub-block path — a file smaller
# than one filesystem block (e.g. 100 bytes) has a 1-block extent but a
# di_size < blocksize.  The write loop writes the full block, then
# ftruncate(outfd, di_size) trims the recovered file to the original
# (sub-block) size.  Verify the recovered size and content match.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_d2
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1

# A tiny file (100 bytes) plus a ~3.5-block file (partial last block).
printf 'sub-block-tiny-content-0123456789' > "$MNT/tiny"      # 32 bytes
python3 -c "import sys; sys.stdout.buffer.write(b'X'*15000)" > "$MNT/partial"  # ~3.6 blocks
TINY_INO=$(inj_ino_of "$MNT/tiny")
PART_INO=$(inj_ino_of "$MNT/partial")
TINY_SHA=$(sha256sum "$MNT/tiny" | awk '{print $1}')
PART_SHA=$(sha256sum "$MNT/partial" | awk '{print $1}')
TINY_ORIG_SIZE=$(stat -c %s "$MNT/tiny")
echo "[inj] tiny_ino=$TINY_INO sha=$TINY_SHA  part_ino=$PART_INO sha=$PART_SHA"
sync
sudo umount "$MNT"
inj_xfsdb_write "$TINY_INO" core.nlinkv2 0
inj_xfsdb_write "$PART_INO" core.nlinkv2 0

inj_run_recover
echo "[inj] rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed"; tail -15 "$OUT/recover.log"; exit 1; }

T_RECOV=$(sudo find "$OUT/RECOVER/files" -name "${TINY_INO}_*.recovered" | head -1)
P_RECOV=$(sudo find "$OUT/RECOVER/files" -name "${PART_INO}_*.recovered" | head -1)
[ -n "$T_RECOV" ] || { echo "FAIL: tiny file not recovered"; exit 1; }
[ -n "$P_RECOV" ] || { echo "FAIL: partial file not recovered"; exit 1; }

# Sizes must match exactly (sub-block trim via ftruncate).
T_SIZE=$(sudo stat -c %s "$T_RECOV")
P_SIZE=$(sudo stat -c %s "$P_RECOV")
[ "$T_SIZE" = "$TINY_ORIG_SIZE" ] || { echo "FAIL: tiny size=$T_SIZE (expected $TINY_ORIG_SIZE)"; exit 1; }
[ "$P_SIZE" = "15000" ] || { echo "FAIL: partial size=$P_SIZE (expected 15000)"; exit 1; }

# Content must match (sha).
T_RSHA=$(sudo sha256sum "$T_RECOV" | awk '{print $1}')
P_RSHA=$(sudo sha256sum "$P_RECOV" | awk '{print $1}')
[ "$T_RSHA" = "$TINY_SHA" ] || { echo "FAIL: tiny content mismatch"; exit 1; }
[ "$P_RSHA" = "$PART_SHA" ] || { echo "FAIL: partial content mismatch"; exit 1; }

echo "[inj] PASS: sub-block (32B) + partial-block (15000B) recovered with exact size + content"
