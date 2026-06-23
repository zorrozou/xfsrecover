#!/bin/bash
# tc_inj_carve_multisig.sh — C6 file-signature carving coverage
#
# Coverage target: recover_carve.c — signature-table dispatch, PDF/ZIP
# terminator paths, SQLite page-count path, multi-block continuation reads.
# M6/tc_M61_carve_pdf only exercises PDF.
#
# Like M6, we dd each signature directly into free blocks (AG 1, high agbno)
# rather than rm'ing real files — rm leaves the freed inode's extent map
# intact so C1 (DEL_MEDIUM) re-claims the blocks and carving finds nothing.
# Each signature gets a 4-block (16 KiB) buffer with magic at offset 0.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_carve
INJ_SIZE_MB=512 inject_init inj_carve
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1,rmapbt=1,finobt=1
sudo umount "$MNT"

AGSIZE_BLK=$(sudo xfs_db -r "$DEV" -c "sb 0" -c "p agblocks" 2>/dev/null | awk '{print $3}')
INJECT_AG=1
# 8 blocks per signature slot (4-block buffer + 4-block gap)
inject_sig() {  # <agbno> <name> <magic-hex>  — writes a 4-block buffer
	local agbno="$1" name="$2"; shift 2
	local fsb=$(( AGSIZE_BLK * INJECT_AG + agbno ))
	python3 - "$@" > /tmp/inj_sig.bin <<PYEOF
import sys
bs=4096
magic=bytes.fromhex(sys.argv[1])
b=magic + b"\x00"*(bs-len(magic))
sys.stdout.buffer.write(b*4)   # 4 blocks
PYEOF
	sudo dd if=/tmp/inj_sig.bin of="$DEV" bs=4096 seek="$fsb" count=4 conv=notrunc 2>/dev/null
}
# PDF + ZIP get terminators in their last block so the terminator paths run.
inject_pdf_zip() {
	local agbno="$1" kind="$2"
	local fsb=$(( AGSIZE_BLK * INJECT_AG + agbno ))
	rm -f /tmp/inj_sig.bin   # avoid sticky-dir denial on stale root-owned file
	python3 - "$kind" > /tmp/inj_sig.bin <<'PYEOF'
import sys
bs=4096; kind=sys.argv[1]
if kind=="pdf":
	b0=b"%PDF-1.4\n"+b"\x00"*(bs-9); b1=b"\x00"*bs
	b2=b"\x00"*(bs-9)+b"\n%%EOF\n"
elif kind=="zip":
	b0=b"PK\x03\x04"+b"\x00"*(bs-4); b1=b"\x00"*bs
	b2=b"\x00"*(bs-4)+b"PK\x05\x06"
sys.stdout.buffer.write(b0+b1+b2)
PYEOF
	sudo dd if=/tmp/inj_sig.bin of="$DEV" bs=4096 seek="$fsb" count=3 conv=notrunc 2>/dev/null
}

BASE=60000
inject_pdf_zip $BASE       pdf
inject_pdf_zip $((BASE+8)) zip
inject_sig $((BASE+16)) jpg   ffd8ff
inject_sig $((BASE+24)) png   89504e470d0a1a0a
inject_sig $((BASE+32)) gz    1f8b08
inject_sig $((BASE+40)) gif   47494638
inject_sig $((BASE+48)) bz2   42686800
inject_sig $((BASE+56)) tiff  49492a00
inject_sig $((BASE+64)) riff  52494646
inject_sig $((BASE+72)) 7z    377abcaf271c
inject_sig $((BASE+80)) elf   7f454c46
# SQLite: needs page_size/page_count fields for sqlite_total_blocks path.
{
	printf 'SQLite format 3\x00'
	dd if=/dev/zero bs=1 count=12 2>/dev/null
	printf '\x10\x00'           # page_size=4096 @ offset 16
	dd if=/dev/zero bs=1 count=10 2>/dev/null
	printf '\x00\x00\x00\x05'   # page_count=5 @ offset 28
	dd if=/dev/zero bs=4096 count=3 2>/dev/null
} | sudo dd of="$DEV" bs=4096 seek=$(( AGSIZE_BLK * INJECT_AG + BASE + 88 )) count=4 conv=notrunc 2>/dev/null

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }

for req in pdf zip jpg png gz sqlite; do
	find "$OUT/RECOVER/files" -name "carve_*_${req}.${req}" -type f 2>/dev/null | grep -q . \
		|| { echo "FAIL: required signature $req not carved"; ls "$OUT/RECOVER/files" | head; exit 1; }
	echo "[inj] carved: $req"
done
echo "[inj] PASS: multi-signature carving exercised (PDF/ZIP terminators + SQLite page-count)"
