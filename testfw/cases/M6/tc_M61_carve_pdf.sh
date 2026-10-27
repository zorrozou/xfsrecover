#!/bin/bash
# M6.1 — 多块 PDF carving (>4KB)
# 注入一个含 %%EOF 终止符的合成 PDF (跨 3 个块)
# 验证：carve 出整文件而非 4KB 头

set -e
. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"

case_init "M6.1_carve-multiblock-pdf"

xfs_prepare_profile DEFAULT "$DEV_TINY"
echo "warm" > "$TARGET_MNT/dummy"; sync; rm "$TARGET_MNT/dummy"; sync
xfs_detach

AGSIZE_BLK=$(sudo xfs_db -r "$DEV_TINY" -c "sb 0" -c "p agblocks" 2>/dev/null \
    | head -1 | awk '{print $3}')
INJECT_AG=1
INJECT_AGBNO=60000
INJECT_FSB=$(( AGSIZE_BLK * INJECT_AG + INJECT_AGBNO ))

# 构造 12KB PDF：第 1 块 PDF 头 + 部分内容；第 2 块全填充；第 3 块尾 + %%EOF
python3 - <<'PYEOF' > /tmp/m61_pdf.bin
import os, sys
BSIZE = 4096

# Block 0: PDF header + filler (header is 14 bytes, pad to 4096)
hdr0 = b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n"
b0 = hdr0 + os.urandom(BSIZE - len(hdr0))
b0 = b0[:BSIZE]
assert len(b0) == BSIZE

# Block 1: pure random
b1 = os.urandom(BSIZE)
assert len(b1) == BSIZE

# Block 2: random tail + %%EOF marker near end
tail = b"\nxref\nstartxref\n100\n%%EOF\n"
b2 = os.urandom(BSIZE - len(tail)) + tail
b2 = b2[:BSIZE]
assert len(b2) == BSIZE

sys.stdout.buffer.write(b0 + b1 + b2)
PYEOF

ls -la /tmp/m61_pdf.bin

# Inject 3 blocks at AG 1 agbno 60000
sudo dd if=/tmp/m61_pdf.bin of="$DEV_TINY" bs=4096 seek="$INJECT_FSB" count=3 \
    conv=notrunc 2>&1 | tail -2

log "running xfsrecover -r..."
( cd "$CASE_OUT" && sudo "$TOOL" -r "$DEV_TINY" ) > "$CASE_LOG.recover" 2>&1 || true

# Check: was a multi-block PDF carved?
log "carve hits:"
grep -E "carved pdf" "$CASE_LOG.recover" | tee -a "$CASE_LOG"

# Find the carved file and verify size
carved=$(sudo find "$CASE_OUT/RECOVER/files" -name "carve_*pdf*" -type f 2>/dev/null | head -1)
if [ -z "$carved" ]; then
    log "FAIL: no PDF carved"; case_done 1; exit 1
fi
# The carving boundary includes %%EOF, not arbitrary trailing padding/newline.
sudo python3 - "$carved" /tmp/m61_pdf.bin <<'PYTEST'
import sys
from pathlib import Path
expected = Path(sys.argv[2]).read_bytes().split(b"%%EOF", 1)[0] + b"%%EOF"
actual = Path(sys.argv[1]).read_bytes()
assert len(expected) > 8192 and actual == expected, (len(actual), len(expected))
PYTEST
log "PASS: multi-block PDF carving, exact bytes through EOF marker"
case_done 0
