#!/bin/bash
# Large-scale scenario driver on the LVM thin-snapshot test bed.
#
#   scenario.sh <name> <scenario> [tool-args...]
#
# Creates thin snapshot vgrec/<name> of vgrec/master (an XFS copy of the
# reference data, never modified), applies <scenario>, runs xfsrecover on
# the snapshot device (read-only) with output under $OUT_BASE/<name>, then
# grades the result with evaluate.py against $GT.  The reference disk
# (/data, vdb) is never touched.
#
# Scenarios:
#   rm_all        rm -rf the whole tree, clean umount
#   rm_wait       rm -rf, wait 3 min (inodegc), clean umount
#   rm_remount    rm -rf, umount, mount + 1 min, umount
#   rm_subset     delete 10% of files (seed 42), write 5 GiB new data, umount
#   rm_dirty      rm -rf one large subtree, then XFS shutdown (no log flush)
#   reformat_xfs  mkfs.xfs -K over the volume (same geometry)
#   reformat_xfs2 mkfs.xfs -K -d agcount=7 (different geometry)
#   reformat_ext4 mkfs.ext4 -E nodiscard over the volume
#   corrupt_sb    zero the primary superblock sector
#   corrupt_ag    zero AGF/AGI/AGFL headers of every AG (unmountable)
set -euo pipefail
NAME=$1; SCEN=$2; shift 2
VG=${VG:-vgrec}
TOOL=${TOOL:-$HOME/xfs_recover-dev/build/db/xfsrecover}
GT=${GT:-/data1/gt_master.tsv}
OUT_BASE=${OUT_BASE:-/data1/runs}
EVAL=${EVAL:-$HOME/tools/evaluate.py}
ROOT=zorrozou_home
DEV=/dev/$VG/$NAME
MNT=/mnt/xr_$NAME
RUN=$OUT_BASE/$NAME
case "$DEV" in /dev/vdb*|/dev/vda*) echo "refusing $DEV"; exit 99;; esac

log() { echo "[$(date +%T)] $NAME: $*"; }
sudo mkdir -p "$MNT" "$RUN"; sudo chown "$USER" "$RUN"
# an aborted earlier run may have left the snapshot mounted
sudo umount "$MNT" 2>/dev/null || true
sudo lvremove -fy "$VG/$NAME" >/dev/null 2>&1 || true
trap 'sudo umount "$MNT" 2>/dev/null || true' EXIT
sudo lvcreate -s -n "$NAME" "$VG/${ORIGIN:-master}" >/dev/null
sudo lvchange -ay -K "$VG/$NAME"
mnt() { sudo mount -o nouuid "$DEV" "$MNT"; }
umnt() { sudo umount "$MNT"; }
LOST=-
log "scenario $SCEN"
case "$SCEN" in
rm_all)
	mnt; sudo rm -rf "$MNT/$ROOT"; umnt ;;
rm_wait)
	# realistic: background inode inactivation finishes before unmount
	mnt; sudo rm -rf "$MNT/$ROOT"; sync; sleep 180; umnt ;;
rm_remount)
	# a later mount processes any inodes still on the unlinked lists
	mnt; sudo rm -rf "$MNT/$ROOT"; umnt; mnt; sleep 60; umnt ;;
rm_subset)
	mnt
	python3 - "$GT" "$MNT/$ROOT" "$RUN/lost.list" <<'PY'
import random, os, sys
gt, root, out = sys.argv[1:4]
rels = [l.split("\t")[0] for l in open(gt, encoding="utf-8", errors="surrogateescape", newline="\n")
        if l.split("\t")[1] != "-1"]
random.Random(42).shuffle(rels)
pick = sorted(rels[: len(rels) // 10])
with open(out, "w", encoding="utf-8", errors="surrogateescape", newline="\n") as f:
    for r in pick: f.write(r + "\n")
PY
	sudo python3 -c '
import os,sys
root=sys.argv[1]
for l in open(sys.argv[2], encoding="utf-8", errors="surrogateescape", newline="\n"):
    try: os.unlink(os.path.join(root, l.rstrip("\n")))
    except OSError: pass' "$MNT/$ROOT" "$RUN/lost.list"
	sudo mkdir -p "$MNT/newdata"
	for i in 1 2 3 4 5; do sudo dd if=/dev/urandom of="$MNT/newdata/n$i" bs=1M count=1024 status=none; done
	umnt; LOST=$RUN/lost.list ;;
rm_dirty)
	mnt; sub=$(ls "$MNT/$ROOT" | head -1)
	awk -F'\t' -v p="$sub/" 'index($1,p)==1{print $1}' "$GT" > "$RUN/lost.list"
	sudo rm -rf "$MNT/$ROOT/$sub"; sudo xfs_io -x -c "shutdown -f" "$MNT"; umnt
	LOST=$RUN/lost.list ;;
reformat_xfs)  sudo mkfs.xfs -f -K -q "$DEV" ;;
reformat_xfs2) sudo mkfs.xfs -f -K -q -d agcount=7 "$DEV" ;;
reformat_ext4) sudo mkfs.ext4 -F -q -E nodiscard "$DEV" ;;
corrupt_sb)    sudo dd if=/dev/zero of="$DEV" bs=512 count=1 conv=notrunc status=none ;;
corrupt_ag)
	ags=$(sudo xfs_db -r -c "sb 0" -c "p agcount" "$DEV" | awk '{print $3}')
	agb=$(sudo xfs_db -r -c "sb 0" -c "p agblocks" "$DEV" | awk '{print $3}')
	for ((a = 0; a < ags; a++)); do
		sudo dd if=/dev/zero of="$DEV" bs=512 seek=$(( a * agb * 8 + 1 )) count=3 conv=notrunc status=none
	done ;;
*) echo "unknown scenario $SCEN"; exit 2 ;;
esac
sync
log "recover: $TOOL $* $DEV"
sudo rm -rf "$RUN/out"
t0=$(date +%s)
set +e
sudo /usr/bin/time -v "$TOOL" "$@" -o "$RUN/out" "$DEV" > "$RUN/tool.out" 2> "$RUN/tool.err"
rc=$?
set -e
t1=$(date +%s)
log "tool rc=$rc in $((t1 - t0))s, peak RSS $(grep 'Maximum resident' "$RUN/tool.err" | awk '{print $6}') KiB"
sudo chown -R "$USER" "$RUN/out" 2>/dev/null || true
python3 "$EVAL" "$GT" "$LOST" "$RUN/out" --json "$RUN/eval.json" > "$RUN/eval.txt" || true
cat "$RUN/eval.txt"
echo "{\"scenario\":\"$SCEN\",\"rc\":$rc,\"seconds\":$((t1 - t0))}" > "$RUN/run.json"
sudo lvremove -fy "$VG/$NAME" >/dev/null
