#!/bin/bash
# tc_inj_journal_activity.sh — C4 journal scan coverage
#
# Coverage target: recover_journal.c — dump_efi_item (EFI log items from
# extent frees), dump_buf_item (buffer log items), the CIL inode-item state
# machine, and the bytewise op parser.  Currently 72%.
#
# Populate the journal with varied record types: large extent files (data
# fork extents) + fsync, then delete them (XFS logs EFI items to free the
# extents), plus many creates / symlinks / dirs (inode log items).  Clean
# umount leaves the records in the journal ring for Pass 5 to scan.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_journal
INJ_SIZE_MB=512 inject_init inj_journal
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

# Extent files -> fsync -> delete (logs EFI to free extents).
for i in 1 2 3 4; do
	python3 -c "import sys;sys.stdout.buffer.write(bytes((b//4096)%256 for b in range(256*1024)))" > "$MNT/big_$i.bin"
	xfs_io -c "fsync" "$MNT/big_$i.bin"
done
rm -f "$MNT"/big_*.bin   # -> EFI records in journal
# Many creates (inode log items) + symlinks + dirs.
for i in $(seq 1 30); do echo data > "$MNT/f_$i"; done
for i in 1 2 3; do ln -s /target/$i "$MNT/sym_$i"; mkdir -p "$MNT/sub_$i"; done
sync
sudo umount "$MNT"

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }

# journal_scan.txt should contain parsed items (inode/EFI/buf).
NJ=$(grep -cE "EFI|inode|INODE|item|dext|DEXT|buf" "$OUT/RECOVER/journal_scan.txt" 2>/dev/null || echo 0)
echo "[inj] journal_scan matched lines=$NJ"
[ "$NJ" -gt 0 ] || { echo "FAIL: journal scan produced no parsed items"; head "$OUT/RECOVER/journal_scan.txt" 2>/dev/null; exit 1; }
echo "[inj] PASS: C4 journal scan parsed inode/EFI/buf items"
