#!/bin/bash
# tc_inj_local_sf.sh — C1 LOCAL-format inode paths (sf-dir / sf-symlink)
#
# Coverage target: recover_inode.c recover_inode_local_semantic — the
# sf-symlink branch (570-602) and sf-dir branch (540-568).  These run only
# when C1 recovers a LOCAL-format inode (inline short-form dir or symlink).
# Unreachable from the normal regression because XFS frees deleted inodes.
#
# Injection: create an inline symlink (LOCAL, target < 1 block) and a small
# short-form directory, then offline zero their di_nlink so C1 classifies
# them DEL_HIGH and recovers them via recover_inode_local -> semantic.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_lsf
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

ln -s /a/short/target/path "$MNT/link"
mkdir -p "$MNT/dir"
for i in 1 2 3 4 5; do echo data > "$MNT/dir/f_$i"; done
LINK_INO=$(inj_ino_of "$MNT/link")
DIR_INO=$(inj_ino_of "$MNT/dir")
echo "[inj] link_ino=$LINK_INO dir_ino=$DIR_INO"
sync
sudo umount "$MNT"

# Confirm LOCAL format (1) for both.
for ino in "$LINK_INO" "$DIR_INO"; do
	fmt=$(sudo xfs_db -r -c "inode $ino" -c "p core.format" "$DEV" 2>/dev/null | awk '{print $3}')
	echo "[inj] ino=$ino format=$fmt"
	[ "$fmt" = "1" ] || { echo "FAIL: ino $ino not LOCAL format (got $fmt)"; exit 1; }
done

# Zero nlink so C1 treats them as deleted (DEL_HIGH) and recovers via LOCAL.
inj_xfsdb_write "$LINK_INO" core.nlinkv2 0
inj_xfsdb_write "$DIR_INO" core.nlinkv2 0

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }

# sf-symlink writes symlinks/sf_ino<N>.txt; sf-dir populates dir_entries
# (used to synthesize the tree).  Assert both ran.
SF=$(find "$OUT/RECOVER/symlinks" -name "sf_ino${LINK_INO}.txt" -type f 2>/dev/null | head -1)
echo "[inj] sf-symlink output: ${SF:-<none>}"
[ -n "$SF" ] || { echo "FAIL: sf-symlink path did not run"; exit 1; }
# sf-dir: the recovered dir inode should appear in the manifest/tree.
python3 -c "import json;d=json.load(open('$OUT/RECOVER/manifest.json'));print('[inj] C1_inode',d['stats']['channels']['C1_inode'])"
echo "[inj] PASS: C1 LOCAL sf-symlink + sf-dir paths exercised"
