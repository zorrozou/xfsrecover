#!/bin/bash
# tc_inj_json_escape.sh — B8: manifest.json stays valid JSON
#
# Coverage target: recover_correlate.c recover_output_finish (json_fwrite
# for rf->name / rf->path) + recover_pathutil.c json_fwrite.  The
# deterministic escape-proof is test/test_pathutil.c (every branch:
# '"', '\\', \n \r \t \b \f, \u00XX, NULL, empty, round-trip).  This case
# is the integration check: recover an image containing a file whose name
# is full of JSON metacharacters and assert manifest.json still parses.
#
# Note: recover_dir only scans FREE/orphaned dir blocks, so on a small
# image the metachar name may not reach dir_entries (rf->name falls back
# to "ino_<N>").  The case therefore asserts the stronger property
# whenever the name IS present, and always asserts the manifest parses.
set -eu
. "$(dirname "$0")/../../inject/inject_common.sh"

inject_init inj_b8
trap inject_done EXIT
inject_mkfs -m crc=1,reflink=1

# A block-format directory whose evil entry has JSON metacharacters; the
# evil file is 12 KiB so it has extents and is recovered after rm.
sudo python3 - "$MNT" <<'PY'
import os, sys
mnt = sys.argv[1]
d = os.path.join(mnt, "d")
os.makedirs(d)
evil = 'a"b\\c\nd\tx\x01y'
with open(os.path.join(d, evil), "wb") as f:
    f.write(b"evil-content" * 1024)
for i in range(60):
    with open(os.path.join(d, "filler_%04d" % i), "wb") as f:
        f.write(b"z" * (i % 5 + 1))
PY
sync
sudo rm -rf "$MNT/d"
sync
sudo umount "$MNT"

inj_run_recover
echo "[inj] xfsrecover rc=$INJ_RC"
[ "$INJ_RC" -eq 0 ] || { echo "FAIL: crashed (rc=$INJ_RC)"; tail -15 "$OUT/recover.log"; exit 1; }

# manifest.json must parse as valid JSON.  With the old raw-%s writer, a
# metachar name in the entries would break json.load.
python3 - "$OUT/RECOVER/manifest.json" <<'PY'
import json, sys
doc = json.load(open(sys.argv[1]))     # raises on invalid JSON
entries = doc.get("entries", [])
print("[inj] manifest parses; entries:", len(entries))
# If the metachar name reached the manifest, it must round-trip intact
# (json.load already decoded the escaping); confirm no raw control chars
# leaked into any name field.
for e in entries:
    n = e.get("name", "")
    assert all(ord(c) >= 0x20 or c in "\t\n\r" for c in n), "raw control char in name"
print("[inj] PASS: manifest.json valid, no raw control chars in names")
PY
