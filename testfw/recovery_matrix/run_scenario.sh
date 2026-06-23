#!/bin/bash
# run_scenario.sh <dev> <scenario> <corpus_dir> <out>
# Build an XFS on <dev>, populate <corpus_dir>, apply <scenario>, run xfsrecover
# into <out>/RECOVER.  Scenarios: rm-clean rm-dirty reformat-xfs reformat-ext4 sb-corrupt
set -eu
DEV="$1"; SCEN="$2"; CORPUS="$3"; OUT="$4"
TOOL=${TOOL:-/mnt/work/xfs_recover/build/db/xfsrecover}
MNT=${MNT:-/mnt/rmat_mnt}
sudo mkdir -p "$MNT"
sudo umount "$MNT" 2>/dev/null || true
sudo mkfs.xfs -f "$DEV" >/dev/null 2>&1
sudo mount -o noatime "$DEV" "$MNT"
sudo cp -a "$CORPUS"/. "$MNT"/
sudo sync

case "$SCEN" in
rm-clean)
	sudo rm -f "$MNT"/*; sudo sync; sudo umount "$MNT"
	sudo "$TOOL" -q -r -s -o "$OUT/RECOVER" "$DEV" ;;
rm-dirty)
	sudo rm -f "$MNT"/*; sudo sync
	sudo xfs_io -c "shutdown -f" "$MNT" 2>/dev/null || true
	sudo umount -l "$MNT" 2>/dev/null || sudo umount -f "$MNT"
	sudo "$TOOL" -q -r -s -o "$OUT/RECOVER" "$DEV" ;;
rm-crash)
	# fsync each file (logs DEXT to journal, NO full sync → journal not
	# checkpointed), then rm + shutdown -f (crash) → journal retains the
	# allocation DEXT → M5 journal DEXT recovery should get near-100% FULL.
	for f in "$MNT"/*; do [ -f "$f" ] && sudo xfs_io -r -c fsync "$f" 2>/dev/null || true; done
	sudo rm -f "$MNT"/*
	sudo xfs_io -c "shutdown -f" "$MNT" 2>/dev/null || true
	sudo umount -l "$MNT" 2>/dev/null || sudo umount -f "$MNT"
	sudo "$TOOL" -q -r -s -o "$OUT/RECOVER" "$DEV" ;;
reformat-xfs)
	sudo umount "$MNT"; sudo mkfs.xfs -K -f "$DEV" >/dev/null 2>&1
	sudo "$TOOL" -q -r -s -o "$OUT/RECOVER" "$DEV" ;;
reformat-ext4)
	sudo umount "$MNT"; sudo mkfs.ext4 -F -q -E nodiscard "$DEV" >/dev/null 2>&1
	sudo "$TOOL" -q -F -r -s -o "$OUT/RECOVER" "$DEV" ;;
sb-corrupt)
	sudo umount "$MNT"
	sudo dd if=/dev/zero of="$DEV" bs=1 count=4 conv=notrunc 2>/dev/null
	sudo "$TOOL" -q -F -r -s -o "$OUT/RECOVER" "$DEV" ;;
*) echo "unknown scenario $SCEN"; exit 2 ;;
esac
echo "[scenario] $SCEN done -> $OUT/RECOVER"
