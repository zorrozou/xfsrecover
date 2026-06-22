#!/bin/bash
# tc_inj_refcount_cow_inject.sh — cover recover_refcount.c dump_cow_extent
#
# Coverage target: recover_refcount.c dump_cow_extent (lines ~120-182) —
# the CoW staging-extent dumper.  tc_inj_refcount_cow relies on dirty CoW
# reservations surviving umount, but the kernel cancels them on clean
# umount, so dump_cow_extent never fired (52% coverage).
#
# Injection: mkfs reflink, create a shared extent (real refcount record),
# then offline set the record's cowflag (XFS_REFC_COW_START bit) via
# xfs_db.  Pass 4.5 walks the refcount btree from refcntroot, sees the
# COW record, and dump_cow_extent writes cow_blocks/<ag>_<agbno>_<len>.bin.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_refc_cow
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1

# A shared extent -> one refcount record (refcount=2).
python3 -c "import sys;sys.stdout.buffer.write(b'x'*(4*1024*1024))" > "$MNT/src.bin"
cp --reflink=always "$MNT/src.bin" "$MNT/clone.bin"
sync
sudo umount "$MNT"

# Confirm the refcount leaf has a record, then set its cowflag.
LVL=$(sudo xfs_db -r -c "agf 0" -c "p refcntlevel" "$DEV" 2>/dev/null | awk '{print $NF}')
echo "[inj] AG0 refcountbt level=$LVL"
REC=$(sudo xfs_db -r -c "agf 0" -c "addr refcntroot" -c "p recs[1]" "$DEV" 2>/dev/null \
	| sed -n 's/^1:\[\([0-9]*\),.*/\1/p')
echo "[inj] refcount rec[1] startblock=$REC"
[ -n "$REC" ] || { echo "FAIL: no refcount record to mark COW"; exit 1; }

sudo xfs_db -x -c "agf 0" -c "addr refcntroot" -c "write recs[1].cowflag 1" "$DEV" >/dev/null 2>&1
echo "[inj] set recs[1].cowflag=1 (XFS_REFC_COW_START)"

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }

NCOW=$(sudo find "$OUT/RECOVER/cow_blocks" -type f 2>/dev/null | wc -l)
echo "[inj] cow_blocks files=$NCOW"
[ "$NCOW" -gt 0 ] || { echo "FAIL: dump_cow_extent did not fire"; exit 1; }

echo "[inj] PASS: dump_cow_extent covered (CoW record injected + dumped)"
