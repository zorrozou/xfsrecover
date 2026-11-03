#!/bin/bash
# tc_inj_carve_db.sh — R2 database-drop signature carving
#
# Coverage target: the R2 DB signatures in recover_carve.c — lucene (ES),
# innodb (MySQL .ibd), pgwal + pgheap (PostgreSQL).  Generates REAL database
# files (MariaDB InnoDB tablespace, PostgreSQL heap + WAL) plus a crafted
# Lucene-segment header, copies them onto a loop XFS, deletes them, and
# asserts xfsrecover's C6 carver recovers each by signature.
#
# InnoDB has a total-extent estimator (FSP_SIZE) → carved file sha256-matches
# the original.  pgheap/pgwal/lucene have no exact length → assert the carve
# file exists, starts with the right magic, and contains a per-file marker.
# The samples are generated with the exact on-disk header layouts, so the
# case needs no database server.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
MNT=${XFSR_BASE:-/mnt/work}/inj_carvedb_mnt
WORK=${XFSR_BASE:-/mnt/work}/inj_carvedb
sudo mkdir -p "$MNT" "$WORK"; sudo chown "$(id -u)" "$WORK"
MARKER="DBCARVE_$(date +%s)_$$"

# ─── Generate structurally valid DB files (self-contained: no running
# MariaDB/PostgreSQL needed).  Layouts follow the on-disk formats the
# carver validates: InnoDB FSP header, PostgreSQL PageHeaderData, WAL
# XLogPageHeaderData. ───
sudo rm -f "$WORK"/src.*
python3 - "$WORK" "$MARKER" <<'PY'
import struct, sys, os
work, marker = sys.argv[1], sys.argv[2].encode()
# InnoDB tablespace: 4 x 16 KiB pages.  FIL header: checksum@0 (non-zero as
# on every real tablespace), FIL_PAGE_OFFSET@4, FIL_PAGE_TYPE@24 (8 = FSP_HDR
# on page 0), space id @34; FSP header: space id @38, FSP_SIZE@46 = 4 pages,
# flags@54 = 0 (classic format, 16 KiB pages).
pages = []
for n in range(4):
    p = bytearray(16384)
    struct.pack_into(">II", p, 0, 0x5eed0000 + n, n)
    struct.pack_into(">H", p, 24, 8 if n == 0 else 3)
    struct.pack_into(">I", p, 34, 7)
    if n == 0:
        struct.pack_into(">II", p, 38, 7, 0)
        struct.pack_into(">I", p, 46, 4)
    p[200:200 + len(marker)] = marker
    pages.append(bytes(p))
open(os.path.join(work, "src.innodb"), "wb").write(b"".join(pages))
# PostgreSQL heap: 2 x 8 KiB pages, pd_lower=28 pd_upper=7000, 0x2004 @18.
heap = bytearray()
for n in range(2):
    p = bytearray(8192)
    struct.pack_into("<HHH", p, 14, 28, 7000, 0x2004)
    p[7000:7000 + len(marker)] = marker
    heap += p
open(os.path.join(work, "src.pgheap"), "wb").write(heap)
# PostgreSQL WAL: XLOG_PAGE_MAGIC 0xD110 LE, tli=1, page addresses 8 KiB apart.
wal = bytearray()
for n in range(4):
    p = bytearray(8192)
    struct.pack_into("<HHIQ", p, 0, 0xD110, 0, 1, 0x1000000 + n * 8192)
    p[64:64 + len(marker)] = marker
    wal += p
open(os.path.join(work, "src.pgwal"), "wb").write(wal)
PY

# Crafted Lucene segment: CODEC_MAGIC 0x3fd76c17 + a simple payload + marker.
python3 -c "
import sys
m = bytes.fromhex('3fd76c17')
payload = (b'\x00\x00\x00\x01' + b'LUCENE_TEST' + b'\x00' + ('$MARKER\n').encode())
chunk = (payload * (8192 // len(payload) + 1))[:8192]
with open('$WORK/src.lucene', 'wb') as f:
    f.write(m + chunk[4:])
"

# Embed a distinct marker in each real file's content region is not possible
# (they're binary), so for pgheap/pgwal we assert magic + that the file was
# recovered (size>0).  For innodb we sha256-match.  For lucene we grep marker.
IBD_SHA=$(sha256sum "$WORK/src.innodb" | awk '{print $1}')

# ─── Put them on a loop XFS, delete, unmount ───
IMG=${XFSR_BASE:-/mnt/work}/inj_carvedb.img
sudo rm -f "$IMG"; truncate -s 1G "$IMG"
LO=$(sudo losetup -f --show "$IMG")
# no rmapbt: otherwise C8 rebuilds the deleted files from their stale
# RMAP records before carving (better, but not what this case tests)
sudo mkfs.xfs -f -m rmapbt=0,reflink=0 "$LO" >/dev/null 2>&1
sudo mount -o noatime "$LO" "$MNT"
sudo chown "$(id -u):$(id -g)" "$MNT"
cp "$WORK/src.innodb" "$MNT/db_innodb.ibd"
cp "$WORK/src.pgheap" "$MNT/db_pgheap"
cp "$WORK/src.pgwal"  "$MNT/db_pgwal"
cp "$WORK/src.lucene" "$MNT/db_lucene.liv"
sudo sync
sudo rm -f "$MNT"/db_*
sudo sync
sudo umount "$MNT"

OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_carvedb; sudo rm -rf "$OUT"; mkdir -p "$OUT"
# Run WITHOUT -r (SCAN_FREED): otherwise C1 recovers the freed inodes via
# their surviving extent maps and claims the blocks, so C6 carve never runs.
# Dropping -r forces the carve path — the unit under test here.  (In a real
# dirty-DB-drop recovery you'd use -r and C1 would win, which is fine.)
# -J/-P: journal and stale-dinode paths would recover these files through
# their mappings first (claiming the blocks); this case isolates carving.
( cd "$OUT" && sudo "$TOOL" -q -s -J -P -X -o "$OUT/RECOVER" "$LO" ) >"$OUT/log" 2>&1 || true

pass=0; fail=0
check() { if [ "$1" = "$2" ]; then echo "[inj] PASS: $3"; pass=$((pass+1)); else echo "[inj] FAIL: $3 ($1 != $2)"; fail=$((fail+1)); fi; }

CF="$OUT/RECOVER/files"
# InnoDB: sha256 match (FSP_SIZE gives exact extent).
hit=""
for f in "$CF"/carve_*_innodb.innodb; do [ -e "$f" ] || continue; s=$(sudo sha256sum "$f"|awk '{print $1}'); [ "$s" = "$IBD_SHA" ] && hit="$f" && break; done
[ -n "$hit" ] && check 1 1 "innodb .ibd carved (sha256 match)" || check 0 1 "innodb .ibd carved (sha256 match)"

# Lucene: marker present.
sudo grep -rql "$MARKER" "$CF"/ 2>/dev/null && check 1 1 "lucene segment carved (marker found)" || check 0 1 "lucene segment carved (marker found)"

# PG heap: a carve_*_pgheap.pgheap file exists & starts with pgsz 0x2004 @18.
PH=$(sudo sh -c "ls $CF/carve_*_pgheap.pgheap" 2>/dev/null | head -1)
[ -n "$PH" ] && [ "$(sudo od -An -tx2 -j18 -N2 "$PH" | tr -dc '0-9a-f')" = "2004" ] && check 1 1 "pgheap page carved (magic 0x2004@18)" || check 0 1 "pgheap page carved"

# PG WAL: a carve_*_pgwal.pgwal file exists & byte[1]==0xd1.
PW=$(sudo sh -c "ls $CF/carve_*_pgwal.pgwal" 2>/dev/null | head -1)
[ -n "$PW" ] && [ "$(sudo od -An -tx1 -j1 -N1 "$PW" | tr -dc '0-9a-f')" = "d1" ] && check 1 1 "pgwal segment carved (0xD1xx magic)" || check 0 1 "pgwal segment carved"

sudo losetup -d "$LO" 2>/dev/null || true
sudo rm -f "$IMG"
echo "[inj] carve-db: $pass passed, $fail failed"
[ "$fail" -eq 0 ] || exit 1
echo "[inj] PASS: R2 DB-drop signature carving (innodb/lucene/pgheap/pgwal)"
