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
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-/mnt/work/xfs_recover/build/db/xfsrecover}
MNT=/mnt/work/inj_carvedb_mnt
WORK=/mnt/work/inj_carvedb
sudo mkdir -p "$MNT" "$WORK"
MARKER="DBCARVE_$(date +%s)_$$"

# ─── Generate real DB files ───
# InnoDB .ibd (MariaDB).  FLUSH ... FOR EXPORT forces the tablespace to disk.
sudo mariadb <<SQL 2>&1 | tail -1
CREATE DATABASE IF NOT EXISTS rectest;
USE rectest;
DROP TABLE IF EXISTS ct;
CREATE TABLE ct (id INT PRIMARY KEY, d VARCHAR(200)) ENGINE=InnoDB;
INSERT INTO ct VALUES (1,REPEAT('I',200)),(2,REPEAT('N',200)),(3,REPEAT('X',200));
FLUSH TABLES ct FOR EXPORT;
SQL
IBD=$(sudo find /var/lib/mysql/rectest -name ct.ibd | head -1)
sudo cp "$IBD" "$WORK/src.innodb"
sudo mariadb -e "UNLOCK TABLES;" rectest 2>/dev/null || true
sudo mariadb -e "DROP TABLE ct;" rectest 2>/dev/null || true

# PostgreSQL heap + WAL.
sudo -u postgres psql -d postgres -c "DROP TABLE IF EXISTS crt;" >/dev/null 2>&1
sudo -u postgres psql -d postgres -c "CREATE TABLE crt(id int, d text); INSERT INTO crt SELECT g, repeat(chr(65+(g%26)),200) FROM generate_series(1,2000) g;" >/dev/null 2>&1
sudo -u postgres psql -d postgres -c "CHECKPOINT;" >/dev/null 2>&1
PGF=$(sudo -u postgres psql -d postgres -tAc "SELECT pg_relation_filepath('crt');" | tr -d ' ')
sudo cp "/var/lib/postgresql/16/main/$PGF" "$WORK/src.pgheap"
WAL=$(sudo -u postgres psql -d postgres -tAc "SELECT pg_walfile_name(pg_current_wal_lsn());" | tr -d ' ')
sudo cp "/var/lib/postgresql/16/main/pg_wal/$WAL" "$WORK/src.pgwal"
sudo -u postgres psql -d postgres -c "DROP TABLE crt;" >/dev/null 2>&1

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
IMG=/mnt/work/inj_carvedb.img
sudo rm -f "$IMG"; truncate -s 1G "$IMG"
LO=$(sudo losetup -f --show "$IMG")
sudo mkfs.xfs -f "$LO" >/dev/null 2>&1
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

OUT=/mnt/work/recover_out/inj_carvedb; sudo rm -rf "$OUT"; mkdir -p "$OUT"
# Run WITHOUT -r (SCAN_FREED): otherwise C1 recovers the freed inodes via
# their surviving extent maps and claims the blocks, so C6 carve never runs.
# Dropping -r forces the carve path — the unit under test here.  (In a real
# dirty-DB-drop recovery you'd use -r and C1 would win, which is fine.)
( cd "$OUT" && sudo "$TOOL" -q -s -P -X -o "$OUT/RECOVER" "$LO" ) >"$OUT/log" 2>&1 || true

pass=0; fail=0
check() { if [ "$1" = "$2" ]; then echo "[inj] PASS: $3"; pass=$((pass+1)); else echo "[inj] FAIL: $3 ($1 != $2)"; fail=$((fail+1)); fi; }

CF="$OUT/RECOVER/files"
# InnoDB: sha256 match (FSP_SIZE gives exact extent).
hit=""
for f in "$CF"/carve_*_innodb.innodb; do [ -e "$f" ] || continue; s=$(sha256sum "$f"|awk '{print $1}'); [ "$s" = "$IBD_SHA" ] && hit="$f" && break; done
[ -n "$hit" ] && check 1 1 "innodb .ibd carved (sha256 match)" || check 0 1 "innodb .ibd carved (sha256 match)"

# Lucene: marker present.
grep -rql "$MARKER" "$CF"/ 2>/dev/null && check 1 1 "lucene segment carved (marker found)" || check 0 1 "lucene segment carved (marker found)"

# PG heap: a carve_*_pgheap.pgheap file exists & starts with pgsz 0x2004 @18.
PH=$(ls "$CF"/carve_*_pgheap.pgheap 2>/dev/null | head -1)
[ -n "$PH" ] && [ "$(sudo od -An -tx2 -j18 -N2 "$PH" | tr -dc '0-9a-f')" = "2004" ] && check 1 1 "pgheap page carved (magic 0x2004@18)" || check 0 1 "pgheap page carved"

# PG WAL: a carve_*_pgwal.pgwal file exists & byte[1]==0xd1.
PW=$(ls "$CF"/carve_*_pgwal.pgwal 2>/dev/null | head -1)
[ -n "$PW" ] && [ "$(sudo od -An -tx1 -j1 -N1 "$PW" | tr -dc '0-9a-f')" = "d1" ] && check 1 1 "pgwal segment carved (0xD1xx magic)" || check 0 1 "pgwal segment carved"

sudo losetup -d "$LO" 2>/dev/null || true
sudo rm -f "$IMG"
echo "[inj] carve-db: $pass passed, $fail failed"
[ "$fail" -eq 0 ] || exit 1
echo "[inj] PASS: R2 DB-drop signature carving (innodb/lucene/pgheap/pgwal)"
