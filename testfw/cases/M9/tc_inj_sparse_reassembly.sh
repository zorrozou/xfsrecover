#!/bin/bash
# tc_inj_sparse_reassembly.sh — D1: sparse reassembly of recovered files
#
# Coverage target: recover_correlate.c recover_output_inode extent-write
# loop (pread + lseek+write).  A recovered file whose original had holes
# (punched extents) must be reassembled sparsely — gaps become holes, not
# zero-filled blocks — so the output consumes far less disk than its size.
#
# Injection: build a file, punch every other block (sparse), nlink-zero it
# so C1 recovers it with its (sparse) extent map.  Assert the recovered
# file's on-disk block count (stat) is well below its size, and that
# SEEK_HOLE/SEEK_DATA report holes.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_d1
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1

# 4 MiB file, punch every other 4 KiB block -> ~512 extents, ~50% sparse.
python3 -c "import sys; sys.stdout.buffer.write(bytes((b//4096)%256 for b in range(4*1024*1024)))" > "$MNT/sparse.bin"
BSIZE=4096
NBLK=$((4*1024*1024 / BSIZE))
args=()
for ((i=1; i<NBLK; i+=2)); do args+=( -c "fpunch $((i*BSIZE)) $BSIZE" ); done
xfs_io "${args[@]}" "$MNT/sparse.bin"
INO=$(inj_ino_of "$MNT/sparse.bin")
echo "[inj] sparse ino=$INO"
sync
sudo umount "$MNT"
inj_xfsdb_write "$INO" core.nlinkv2 0

inj_run_recover
echo "[inj] rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed"; tail -15 "$OUT/recover.log"; exit 1; }

RECOV=$(sudo find "$OUT/RECOVER/files" -name "${INO}_*.recovered" | head -1)
[ -n "$RECOV" ] || { echo "FAIL: no recovered file for ino $INO"; exit 1; }

# Verify sparseness: on-disk blocks (512B units) << size/512.
sudo python3 -c "
import os, sys
p = sys.argv[1]
st = os.stat(p)
size = st.st_size
blocks_bytes = st.st_blocks * 512
print('[inj] recovered size=%d ondisk=%d (%.1f%% allocated)' % (size, blocks_bytes, 100.0*blocks_bytes/size if size else 0))
# ~50% punched -> allocated should be well under 80% of size
assert size == 4*1024*1024, 'wrong size %d' % size
assert blocks_bytes < size * 8 // 10, 'recovered file not sparse (ondisk=%d)' % blocks_bytes
# SEEK_HOLE/SEEK_DATA: there must be at least one data region after a hole
fd = os.open(p, os.O_RDONLY)
data = os.lseek(fd, 0, os.SEEK_DATA)
hole = os.lseek(fd, data, os.SEEK_HOLE)
os.close(fd)
assert hole > data, 'no hole found via SEEK_HOLE (data=%d hole=%d)' % (data, hole)
print('[inj] PASS: recovered file is sparse (holes present, ondisk < 80%% of size)')
" "$RECOV"
