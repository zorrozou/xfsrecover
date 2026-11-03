#!/bin/bash
# TAG: carve coverage
# tc_F20_carve_formats.sh — C6 signature carving, end to end.
#
# On a V5 filesystem without rmapbt and with the journal skipped (-J), a
# deleted file's inode is zeroed by current kernels, so only carving can
# find it.  Each format below has an exact-length rule (terminator, header
# size field or container walk); the carved file must equal the original.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"
INJ_SIZE_MB=512 inject_init f20
trap inject_done EXIT
inject_mkfs -m crc=1,rmapbt=0,reflink=0
python3 - "$MNT" <<'PY'
import os, struct, sys, zlib, random
d = sys.argv[1]; r = random.Random(7)
def body(n): return bytes(r.getrandbits(8) | 1 for _ in range(n))   # no zero runs
def w(name, data): open(os.path.join(d, name), "wb").write(data)
def chunk(t, p): return struct.pack(">I", len(p)) + t + p + struct.pack(">I", zlib.crc32(t + p))
w("a.png", b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", body(13)) + chunk(b"IDAT", body(20000)) + chunk(b"IEND", b""))
w("a.gif", b"GIF89a" + body(9000).replace(b"\x3b", b"\x3c") + b"\x3b")
w("a.jpg", b"\xff\xd8\xff\xe0" + body(15000).replace(b"\xff", b"\xfe") + b"\xff\xd9")
bmp = body(30000); w("a.bmp", b"BM" + struct.pack("<I", len(bmp) + 6) + bmp)
wav = b"WAVE" + body(25000); w("a.wav", b"RIFF" + struct.pack("<I", len(wav)) + wav)
w("a.pdf", b"%PDF-1.7\n" + body(12000).replace(b"%", b"&") + b"\n%%EOF")
z = b"PK\x03\x04" + body(10000).replace(b"PK", b"QK") + b"PK\x05\x06" + bytes(16) + struct.pack("<H", 5) + b"hello"
w("a.zip", z)
pg = 4096; db = bytearray(pg * 3); db[:16] = b"SQLite format 3\x00"
struct.pack_into(">H", db, 16, pg); struct.pack_into(">I", db, 28, 3)
db[100:] = body(len(db) - 100); w("a.sqlite", bytes(db))
ftyp = struct.pack(">I", 24) + b"ftypisom" + b"\0\0\0\0isomavc1"
moov = struct.pack(">I", 3008) + b"moov" + body(3000)
mdat = struct.pack(">I", 1) + b"mdat" + struct.pack(">Q", 16 + 40000) + body(40000)
w("a.mp4", ftyp + moov + mdat)
PY
( cd "$MNT" && sha256sum a.* ) > "$OUT/orig.sha"
sync; rm -f "$MNT"/a.*; sync; sleep 1
sudo umount "$MNT"
sudo "$TOOL" -J -o "$OUT/RECOVER" "$DEV" > "$OUT/verbose.log" 2>&1 || { echo "FAIL: rc"; exit 1; }
grep -q "C6: carved" "$OUT/verbose.log" || { echo "FAIL: verbose carve lines missing"; exit 1; }
fail=0
while read -r sha name; do
	ext=${name#a.}; [ "$ext" = wav ] && ext=riff
	if sudo sh -c "sha256sum $OUT/RECOVER/files/carve_*_$ext.$ext 2>/dev/null" | grep -q "^$sha"; then
		echo "[f20] exact: $name"
	else
		echo "[f20] FAIL: $name not carved byte-exact"; fail=1
	fi
done < "$OUT/orig.sha"
[ $fail -eq 0 ] || { sudo ls -la "$OUT/RECOVER/files"; exit 1; }
echo "[f20] PASS: all formats carved byte-exact"
