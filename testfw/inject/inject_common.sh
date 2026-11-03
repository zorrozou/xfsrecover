#!/bin/bash
# ─────────────────────────────────────────────────────────────────
# inject_common.sh — shared helpers for corruption-injection cases.
#
# These cases build small XFS images with specific on-disk structures
# (multi-level btrees, many extents, fragmented free space, reflinks),
# then corrupt selected fields/bytes with xfs_db -x or dd, and run
# xfsrecover to exercise code paths the normal regression can't reach
# (btree internal-node branches, OOB/error guards, stale-field replay).
#
# They are coverage-oriented: run them explicitly for gcovr, e.g.
#   bash testfw/cases/M9/tc_inj_multilevel_bmbt_c1.sh
# Most assert "no crash + sane behavior"; some assert exact recall.
# ─────────────────────────────────────────────────────────────────

# inject_init <case_name>
# Sets up DEV (a loopback unless DEV_BIG/DEV_TINY overridden), MNT, OUT.
inject_init() {
	INJ_CASE="${1:-inj}"
	TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
	# Default to a fresh 1 GiB loopback (Pass 3 reads every free block,
	# so big devices are impractically slow for injection cases).
	if [ -z "${DEV:-}" ]; then
		INJ_IMG=${INJ_IMG:-${XFSR_BASE:-/mnt/work}/inj_${INJ_CASE}.img}
		truncate -s ${INJ_SIZE_MB:-1024}M "$INJ_IMG"
		DEV=$(sudo losetup -f --show "$INJ_IMG")
		INJ_LOOP="$DEV"
		sudo blockdev --setrw "$DEV"
	fi
	MNT=${MNT:-${XFSR_BASE:-/mnt/work}/inj_mnt}
	OUT=${OUT:-${XFSR_BASE:-/mnt/work}/recover_out/${INJ_CASE}}
	sudo rm -rf "$OUT"; mkdir -p "$OUT" "$MNT"
}

# inject_mkfs <profile-opts>
inject_mkfs() {
	sudo mkfs.xfs -f "$@" "$DEV" >/dev/null
	sudo mount -o noatime "$DEV" "$MNT"
	sudo chown "$(id -u):$(id -g)" "$MNT"
}

# inject_done — unmount + detach loopback if we made one.
inject_done() {
	sudo umount -f "$MNT" 2>/dev/null || sudo umount -l "$MNT" 2>/dev/null || true
	[ -n "${INJ_LOOP:-}" ] && sudo losetup -d "$INJ_LOOP" 2>/dev/null || true
}

# inj_run_recover <extra-flags...> — run xfsrecover on $DEV into $OUT/RECOVER.
# Returns rc in INJ_RC (does not exit on failure under set -e).
inj_run_recover() {
	INJ_RC=0
	( cd "$OUT" && sudo "$TOOL" -q -r -s -P -X -o "$OUT/RECOVER" "$@" "$DEV" ) \
		> "$OUT/recover.log" 2>&1 || INJ_RC=$?
}

# inj_xfsdb_write <inode> <field> <value>  — offline field corruption.
inj_xfsdb_write() {
	sudo xfs_db -x -c "inode $1" -c "write $2 $3" "$DEV" >/dev/null 2>&1
}

# inj_ino_of <file> — print the inode number of a file on the mounted fs.
inj_ino_of() { stat -c %i "$1"; }

# inj_force_multilevel_bmbt <file> <total_bytes>
# Write a per-block-distinct pattern then punch every other 4 KiB block,
# yielding ~N/8192 extents (>251 for >=4 MiB -> 2-level BMBT, format=3).
inj_force_multilevel_bmbt() {
	local f="$1" bytes="$2" bs=4096
	python3 -c "import sys; sys.stdout.buffer.write(bytes((b//$bs)%256 for b in range($bytes)))" > "$f"
	local nblk=$((bytes/bs))
	local args=()
	local i
	for ((i=1; i<nblk; i+=2)); do args+=( -c "fpunch $((i*bs)) $bs" ); done
	xfs_io "${args[@]}" "$f"
}

# inj_assert_multilevel <inode> — confirm the inode is BTREE format (3)
# with >251 extents (i.e. at least a 2-level BMBT). Aborts the case if not.
inj_assert_multilevel_bmbt() {
	local ino="$1"
	local fmt nxt
	fmt=$(sudo xfs_db -r -c "inode $ino" -c "p core.format" "$DEV" 2>/dev/null | awk '{print $3}')
	nxt=$(sudo xfs_db -r -c "inode $ino" -c "p core.nextents" "$DEV" 2>/dev/null | awk '{print $3}')
	echo "[inj] inode=$ino format=$fmt nextents=$nxt"
	[ "$fmt" = "3" ] || { echo "FAIL: expected BTREE format (3), got $fmt"; return 1; }
	[ "${nxt:-0}" -gt 251 ] || { echo "FAIL: expected >251 extents, got $nxt"; return 1; }
	return 0
}

# inj_assert_3level_bmbt <inode> — confirm >=3-level BMBT (nextents > 5020,
# the 2-level capacity for a 512 B inode: ~20 bmdr ptrs * ~251 leaf recs).
# A 3-level BMBT is required to exercise walk_extents_btree_block's internal-
# node branch (XFS_BMBT_PTR_ADDR) and walk_bmbt_children's recursion.
inj_assert_3level_bmbt() {
	local ino="$1"
	inj_assert_multilevel_bmbt "$ino" || return 1
	local nxt
	nxt=$(sudo xfs_db -r -c "inode $ino" -c "p core.nextents" "$DEV" 2>/dev/null | awk '{print $3}')
	[ "${nxt:-0}" -gt 5020 ] || { echo "FAIL: need >5020 extents for 3-level BMBT, got $nxt"; return 1; }
	return 0
}

# inj_stale_copy <file-on-$MNT> <fake-ino|-> [--nrext64]
#   Captures the file's dinode, deletes the file (its blocks become free but
#   keep their data), then plants the captured dinode — with fake-ino as di_ino
#   — in the second-to-last block of AG 0, which a nearly empty fs never uses.
#   Leaves the fs unmounted.  Sets INJ_STALE_SHA to the original content hash.
inj_stale_copy() {
	local f="$1" fake="$2"; shift 2
	local ino py
	py="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/stale_copy.py"
	ino=$(stat -c %i "$f")
	INJ_STALE_SHA=$(sha256sum "$f" | cut -c1-64)
	local name=${f#$MNT/}
	sync; sudo umount "$MNT"
	sudo python3 "$py" capture "$DEV" "$ino" "$OUT/stale_dinode.bin"
	sudo mount -o noatime "$DEV" "$MNT"
	rm -f "$MNT/$name"; sync; sleep 1
	sudo umount "$MNT"
	local agblocks bsize
	agblocks=$(sudo xfs_db -r -c "sb 0" -c "p agblocks" "$DEV" | awk '{print $3}')
	bsize=$(sudo xfs_db -r -c "sb 0" -c "p blocksize" "$DEV" | awk '{print $3}')
	INJ_STALE_BYTE=$(( (agblocks - 2) * bsize ))
	sudo python3 "$py" plant "$DEV" "$OUT/stale_dinode.bin" "$fake" "$INJ_STALE_BYTE" "$@"
	echo "[inj] stale copy of ino $ino (deleted) planted at byte $INJ_STALE_BYTE as ino $fake"
}

# inj_zero_all_sbs <dev>: destroy the magic of the primary AND every backup
# superblock, so no XFS geometry survives on the device.
inj_zero_all_sbs() {
	# Geometry fields of the primary SB survive a damaged magic: read them raw.
	sudo python3 - "$1" <<'PY'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    sb = f.read(512)
    bs = struct.unpack_from(">I", sb, 4)[0]
    agb, agc = struct.unpack_from(">II", sb, 84)
    for a in range(agc):
        f.seek(a * agb * bs); f.write(b"\0\0\0\0")
PY
}
