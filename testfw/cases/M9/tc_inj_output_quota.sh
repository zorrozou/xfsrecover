#!/bin/bash
# tc_inj_output_quota.sh — B5: output quota (-M) caps recovered data
#
# Coverage target: recover_correlate.c recover_quota_exceeded +
# recover_output_inode, recover_carve.c, recover_segscan.c emit_segment
# (the quota checks added in B5).  A runaway recovery on a huge/looping
# image could fill the disk; -M <MiB> makes channels stop writing once
# stats.bytes_recovered reaches the ceiling.
#
# Injection: create 5 × 4 MiB files (20 MiB total recoverable), offline
# zero their nlink so C1 recovers them with extents intact.  Run once
# with -M 4 (cap ~4 MiB) and once uncapped.  Assert the capped run
# recovers far less than 20 MiB and still returns 0; the uncapped run
# recovers the lot.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

INJ_SIZE_MB=512 inject_init inj_b5
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1

# 5 × 4 MiB files with distinct content.
for i in 1 2 3 4 5; do
	python3 -c "import sys; i=int(sys.argv[1]); sys.stdout.buffer.write(bytes((i*37+j)&255 for j in range(4*1024*1024)))" "$i" \
		> "$MNT/f_$i"
done
INOS=()
for i in 1 2 3 4 5; do INOS+=("$(inj_ino_of "$MNT/f_$i")"); done
echo "[inj] file inos: ${INOS[*]}"
sync
sudo umount "$MNT"

# Zero nlink on all five so C1 recovers them (extents stay intact).
for ino in "${INOS[@]}"; do
	inj_xfsdb_write "$ino" core.nlinkv2 0
done

run_recover_with_cap() {
	local cap="$1" out="$2"
	sudo rm -rf "$out"; mkdir -p "$out"
	local rc=0 args=(-q -r -s -P -X -o "$out/RECOVER")
	[ -n "$cap" ] && args+=(-M "$cap")
	( cd "$out" && sudo "$TOOL" "${args[@]}" "$DEV" ) > "$out/recover.log" 2>&1 || rc=$?
	echo "$rc"
}

get_bytes_recovered() {
	sudo cat "$1/RECOVER/manifest.json" 2>/dev/null | \
		python3 -c "import json,sys;print(json.load(sys.stdin)['stats']['bytes_recovered'])"
}

# Capped run: -M 4 (4 MiB).
RC=$(run_recover_with_cap 4 "$OUT")
echo "[inj] capped (-M 4) rc=$RC"
[ "$RC" -eq 0 ] || { echo "FAIL: capped run crashed (rc=$RC)"; tail -15 "$OUT/recover.log"; exit 1; }
CAPPED=$(get_bytes_recovered "$OUT")
echo "[inj] capped bytes_recovered=$CAPPED"

# Uncapped run for comparison.
OUT2=${XFSR_BASE:-/mnt/work}/recover_out/inj_b5_uncapped
RC2=$(run_recover_with_cap "" "$OUT2")
echo "[inj] uncapped rc=$RC2"
[ "$RC2" -eq 0 ] || { echo "FAIL: uncapped run crashed (rc=$RC2)"; tail -15 "$OUT2/recover.log"; exit 1; }
UNCAPPED=$(get_bytes_recovered "$OUT2")
echo "[inj] uncapped bytes_recovered=$UNCAPPED"

# 20 MiB total available (5 × 4 MiB).
CAP_BYTES=$((4 * 1024 * 1024))
# The check is at the top of each file's recovery, so at most one file
# (4 MiB) can be written past the ceiling: capped <= cap + one_file.
if [ "$CAPPED" -gt $((CAP_BYTES + 4*1024*1024)) ]; then
	echo "FAIL: capped run exceeded cap+slack ($CAPPED > $((CAP_BYTES + 4*1024*1024)))"
	exit 1
fi
if [ "$CAPPED" -ge "$UNCAPPED" ]; then
	echo "FAIL: capped run ($CAPPED) did not reduce output vs uncapped ($UNCAPPED)"
	exit 1
fi
# Uncapped should recover (close to) all 20 MiB.
if [ "$UNCAPPED" -lt $((16 * 1024 * 1024)) ]; then
	echo "FAIL: uncapped run recovered too little ($UNCAPPED < 16 MiB)"
	exit 1
fi

echo "[inj] PASS: -M capped output at $CAPPED bytes (uncapped $UNCAPPED), no crash"
