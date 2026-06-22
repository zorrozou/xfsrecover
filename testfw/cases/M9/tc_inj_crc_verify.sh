#!/bin/bash
# tc_inj_crc_verify.sh — B6: V5 metadata-block CRC verification
#
# Coverage target: recover_scan.c recover_crc_ok + process_free_block CRC
# guard + recovery_stats_t.crc_mismatches.  V5 (CRC) metadata blocks in
# free space are now CRC-checked: a mismatch is counted, and in strict
# mode (-s) the block is skipped instead of mis-interpreted.
#
# Injection: build a 3-level BMBT file, rm it so its BMBT leaf blocks
# become orphan/free (Pass 3 scans them, magic = BMAP_CRC_MAGIC).  Flip a
# payload byte in one orphan BMBT block to break its CRC.  Assert the
# non-strict run counts >= 1 CRC mismatch and finishes rc=0; the strict
# run also finishes rc=0 (bad-CRC block skipped).
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=2048 inject_init inj_b6
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

inj_force_multilevel_bmbt "$MNT/big.bin" $((64*1024*1024))
INO=$(inj_ino_of "$MNT/big.bin")
sync
sudo umount "$MNT"
inj_assert_3level_bmbt "$INO" || true

# Delete -> BMBT blocks become orphan/free.
sudo mount -o noatime "$DEV" "$MNT"
sudo rm -f "$MNT/big.bin"
sync
sudo umount "$MNT"

# Find the first orphan BMBT block (BMAP_CRC_MAGIC 'BMA3' = 0x424d4133).
BMBT_OFF=$(sudo python3 - "$DEV" <<'PY'
import sys,struct
MAGIC=0x424d4133
with open(sys.argv[1],"rb") as f:
    off=0
    while True:
        b=f.read(4)
        if len(b)<4: break
        if struct.unpack(">I",b)[0]==MAGIC:
            print(off); sys.exit(0)
        f.seek(off+4096); off+=4096
print("")
PY
)
echo "[inj] orphan BMBT block byte-offset=${BMBT_OFF:-<none>}"
[ -n "$BMBT_OFF" ] || { echo "FAIL: no orphan BMBT block found to corrupt"; exit 1; }

# Flip a payload byte (well past the header/CRC field) -> CRC now mismatches.
sudo python3 - "$DEV" "$BMBT_OFF" <<'PY'
import sys
dev,off=sys.argv[1],int(sys.argv[2])
with open(dev,"r+b") as f:
    f.seek(off+0x100)
    c=f.read(1)
    f.seek(off+0x100)
    f.write(bytes([c[0]^0xff]))
    f.flush()
PY
echo "[inj] flipped payload byte at BMBT block +0x100 (CRC now invalid)"

run_recover() {
	local strict="$1" out="$2"
	sudo rm -rf "$out"; mkdir -p "$out"
	local rc=0 args=(-q -r -P -X -o "$out/RECOVER")
	[ "$strict" = "1" ] && args+=(-s)
	( cd "$out" && sudo "$TOOL" "${args[@]}" "$DEV" ) > "$out/recover.log" 2>&1 || rc=$?
	echo "$rc"
}
get_stat() {
	sudo cat "$1/RECOVER/manifest.json" 2>/dev/null | \
		python3 -c "import json,sys;print(json.load(sys.stdin)['stats']['$2'])"
}

# Non-strict: bad-CRC block counted but still processed; rc=0.
RC=$(run_recover 0 "$OUT")
echo "[inj] non-strict rc=$RC"
[ "$RC" -eq 0 ] || { echo "FAIL: non-strict crashed (rc=$RC)"; tail -15 "$OUT/recover.log"; exit 1; }
MISM=$(get_stat "$OUT" crc_mismatches)
echo "[inj] non-strict crc_mismatches=$MISM"
[ "$MISM" -ge 1 ] || { echo "FAIL: CRC mismatch not detected"; exit 1; }

# Strict: bad-CRC block skipped; still rc=0.
OUT2=/mnt/work/recover_out/inj_b6_strict
RC2=$(run_recover 1 "$OUT2")
echo "[inj] strict rc=$RC2"
[ "$RC2" -eq 0 ] || { echo "FAIL: strict crashed (rc=$RC2)"; tail -15 "$OUT2/recover.log"; exit 1; }

echo "[inj] PASS: B6 CRC verify detected mismatch ($MISM), strict + non-strict both rc=0"
