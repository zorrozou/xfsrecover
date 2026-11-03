#!/bin/bash
# TAG: journal
# tc_F25_large_log.sh — a journal larger than 512 MiB (mkfs default for
# devices of 1 TiB and more) must be scanned completely.  Files are
# deleted and the fs is shut down with the log forced: only the committed
# unlinks in the log show that the on-disk (still linked) inodes are gone.
set -u
. "$(dirname "$0")/../../inject/inject_common.sh"
INJ_SIZE_MB=8192 inject_init f25
trap inject_done EXIT
inject_mkfs -l size=1200m
mkdir "$MNT/d"
for i in $(seq 1 200); do head -c $((i * 1001)) /dev/urandom > "$MNT/d/f$i"; done
( cd "$MNT" && sha256sum d/* ) > "$OUT/orig.sha"
sync; sudo xfs_freeze -f "$MNT"; sudo xfs_freeze -u "$MNT"
# push the log head past 512 MiB first, so the records that matter sit
# beyond the old scan limit
for r in $(seq 1 60); do (cd "$MNT" && mkdir c$r && seq 1 2000 | sed "s|^|c$r/|" | xargs touch && rm -rf c$r && sync); done
rm -rf "$MNT/d"
sudo xfs_io -x -c "shutdown -f" "$MNT"; sleep 1
sudo umount "$MNT" || sudo umount -l "$MNT"
t0=$(date +%s)
sudo "$TOOL" -q -X -o "$OUT/RECOVER" "$DEV" > "$OUT/run.log" 2>&1 || { echo "FAIL: rc"; tail "$OUT/run.log"; exit 1; }
echo "[f25] recovery took $(( $(date +%s) - t0 ))s"
grep -q "journal size unsupported" "$OUT/run.log" && { echo "FAIL: log skipped"; exit 1; }
n=$(sudo python3 - "$OUT/orig.sha" "$OUT/RECOVER" <<'PY'
import hashlib, json, os, sys
want = {l.split()[0] for l in open(sys.argv[1])}
o = sys.argv[2]; got = set()
for e in json.load(open(o + "/manifest.json"))["entries"]:
    p = os.path.join(o, e["file"])
    if os.path.isfile(p):
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        if h in want: got.add(h)
print(len(got))
PY
)
echo "[f25] exact: $n / 200"
[ "$n" -eq 200 ] && echo "[f25] PASS" || { echo "[f25] FAIL"; exit 1; }
