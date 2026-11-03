#!/bin/bash
# TAG: journal
# tc_F26_external_log.sh — journal on a separate log device (-L).
# rm + forced shutdown: the unlinks exist only in the external log.
set -u
. "$(dirname "$0")/../../inject/inject_common.sh"
INJ_SIZE_MB=1024 inject_init f26
trap 'inject_done; sudo losetup -d "$LOGDEV" 2>/dev/null' EXIT
truncate -s 128M "$OUT/log.img"; LOGDEV=$(sudo losetup -f --show "$OUT/log.img")
sudo mkfs.xfs -q -f -l logdev="$LOGDEV" "$DEV"
sudo mount -o logdev="$LOGDEV" "$DEV" "$MNT"; sudo chown "$(id -u)" "$MNT"
mkdir "$MNT/d"; for i in $(seq 1 50); do head -c $((i * 2003)) /dev/urandom > "$MNT/d/f$i"; done
( cd "$MNT" && sha256sum d/* ) > "$OUT/orig.sha"
sync; sudo xfs_freeze -f "$MNT"; sudo xfs_freeze -u "$MNT"
rm -rf "$MNT/d"; sudo xfs_io -x -c "shutdown -f" "$MNT"; sleep 1
sudo umount "$MNT" || sudo umount -l "$MNT"
count() {
	sudo python3 - "$OUT/orig.sha" "$1" <<'PY'
import hashlib, json, os, sys
want = {l.split()[0] for l in open(sys.argv[1])}; o = sys.argv[2]; got = set()
for e in json.load(open(o + "/manifest.json"))["entries"]:
    p = os.path.join(o, e["file"])
    if os.path.isfile(p):
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        if h in want: got.add(h)
print(len(got))
PY
}
sudo "$TOOL" -q -X -o "$OUT/nolog" "$DEV" > "$OUT/nolog.log" 2>&1 || { echo "FAIL: rc without -L"; exit 1; }
grep -q "external journal: pass its device with -L" "$OUT/nolog.log" || { echo "FAIL: no -L hint"; exit 1; }
sudo "$TOOL" -q -X -L "$LOGDEV" -o "$OUT/withlog" "$DEV" > "$OUT/withlog.log" 2>&1 || { echo "FAIL: rc with -L"; exit 1; }
a=$(count "$OUT/nolog"); b=$(count "$OUT/withlog")
echo "[f26] without -L: $a / 50, with -L: $b / 50"
[ "$b" -eq 50 ] && echo "[f26] PASS" || { echo "[f26] FAIL"; exit 1; }
