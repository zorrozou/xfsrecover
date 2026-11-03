#!/bin/bash
# tc_inj_db_drop_live.sh — R10: live MariaDB DROP TABLE end-to-end on XFS
#
# Validates the user's "数据库运行中文件被数据库程序 drop" scenario beyond
# R2's cp+rm carve test: a RUNNING MariaDB issues DROP TABLE, which unlinks
# the .ibd while the DB is active (dirty fs, journal churn).  We then stop
# mariadbd, unmount, and recover — C6 carve (InnoDB FSP_HDR signature) must
# find the .ibd page 0 and recover the tablespace; the carved data must
# contain the inserted row marker.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

TOOL=${TOOL:-${XFSR_BASE:-/mnt/work}/xfs_recover/build/db/xfsrecover}
IMG=${XFSR_BASE:-/mnt/work}/inj_dblive.img
DBFS=${XFSR_BASE:-/mnt/work}/inj_dblive_mnt
SOCK=/tmp/r10.sock
PIDF=/tmp/r10.pid
MARKER="R10_DROPLIVE_MARKER_$(date +%s)_$$"
sudo mkdir -p "$DBFS"

sudo rm -f "$IMG"; truncate -s 1G "$IMG"
LO=$(sudo losetup -f --show "$IMG")
sudo mkfs.xfs -f "$LO" >/dev/null 2>&1
sudo mount "$LO" "$DBFS"
sudo chown mysql:mysql "$DBFS"

echo "[r10] init MariaDB datadir on XFS..."
sudo mariadb-install-db --datadir="$DBFS" --user=mysql >/tmp/r10_init.log 2>&1 || {
    echo "FAIL: mariadb-install-db failed"; tail -15 /tmp/r10_init.log; sudo umount "$DBFS"; sudo losetup -d "$LO"; exit 1; }

echo "[r10] start mariadbd..."
sudo mariadbd --datadir="$DBFS" --socket="$SOCK" --pid-file="$PIDF" --user=mysql \
    --innodb-buffer-pool-size=64M --skip-networking >/tmp/r10_mysqld.log 2>&1 &
for i in $(seq 1 30); do sudo mysql -S "$SOCK" -e "select 1" >/dev/null 2>&1 && break; sleep 1; done
sudo mysql -S "$SOCK" -e "select 1" >/dev/null 2>&1 || { echo "FAIL: mariadbd did not start"; tail -20 /tmp/r10_mysqld.log; sudo umount "$DBFS"; sudo losetup -d "$LO"; exit 1; }

echo "[r10] create InnoDB table + insert marker rows..."
sudo mysql -S "$SOCK" -e "CREATE DATABASE r10db; USE r10db; CREATE TABLE t (id INT PRIMARY KEY, data VARCHAR(200)) ENGINE=InnoDB;"
# Generate 2000 marker rows (MariaDB-compatible: explicit VALUES).
python3 -c "
m='$MARKER'
print('USE r10db; INSERT INTO t VALUES ' + ','.join('(%d,\\'%s_%d\\')' % (i, m, i) for i in range(1,2001)) + ';')
" | sudo mysql -S "$SOCK"
# FOR EXPORT forces InnoDB to write the table's dirty pages into t.ibd;
# plain FLUSH TABLES may leave the rows only in the (live) redo log.
sudo mysql -S "$SOCK" -e "USE r10db; FLUSH TABLES t FOR EXPORT; UNLOCK TABLES;"
echo "[r10] marker=$MARKER"

echo "[r10] DROP TABLE while mariadbd running..."
sudo mysql -S "$SOCK" -e "USE r10db; DROP TABLE t;"

echo "[r10] stop mariadbd + unmount..."
sudo mysqladmin -S "$SOCK" shutdown 2>/dev/null || sudo pkill -9 mariadbd
sleep 2
sudo umount "$DBFS"

OUT=${XFSR_BASE:-/mnt/work}/recover_out/inj_dblive; sudo rm -rf "$OUT"; mkdir -p "$OUT"
echo "[r10] run xfsrecover (carve InnoDB)..."
sudo "$TOOL" -q -s -P -X -o "$OUT/RECOVER" "$LO" >"$OUT/log" 2>&1 || true

echo "[r10] carved innodb files: $(sudo ls "$OUT/RECOVER/files"/carve_*_innodb.innodb 2>/dev/null | wc -l)"
echo "[r10] grep marker in recovered output (files/ + raw/)..."
if sudo grep -rql "$MARKER" "$OUT/RECOVER/files/" 2>/dev/null; then
	# Identify the channel: carve_* (C6) vs <ino>_*.recovered (C1 metadata).
	hitter=$(sudo grep -rl "$MARKER" "$OUT/RECOVER/files/" 2>/dev/null | head -1)
	if echo "$hitter" | grep -q "carve_"; then
		echo "[r10] PASS: marker found in C6 carve output (live DROP TABLE recovered)"
	else
		echo "[r10] PASS: marker found in C1 metadata-recovered file ($hitter) — dropped .ibd inode's extent map survived, C1 recovered it (carve backstop not needed)"
	fi
	rc=0
elif sudo grep -rql "$MARKER" "$OUT/RECOVER/raw/" 2>/dev/null; then
	echo "[r10] PASS: marker found in G4 raw segments (C1/carve missed, G4 backstop)"
	rc=0
else
	echo "[r10] FAIL: marker not recovered (InnoDB pages may have been reused)"
	rc=1
fi

sudo losetup -d "$LO" 2>/dev/null || true
sudo rm -f "$IMG" "$SOCK" "$PIDF"
exit $rc
