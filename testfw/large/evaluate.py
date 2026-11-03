#!/usr/bin/env python3
"""Grade an xfsrecover output directory against ground truth.

Ground truth TSV (gt_hash.py): relpath, size, sha256, ino — inode numbers of
the master copy, which thin snapshots share, so inode-attributed outputs can
be checked directly.

Per lost original file:
  EXACT    some output has identical size + SHA-256
  PREFIX   an output attributed to the same inode starts with the exact
           original bytes (size estimated, e.g. block-rounded)
  ZEROTAIL the output's size was estimated; it equals the original once
           zero bytes are appended up to the original size (<= size_max)
  PARTIAL  an output attributed to the same inode exists but differs
  MISS     nothing
PATH_OK: the manifest "tree" path of the matching output ends with the
original relative path (counted for EXACT/PREFIX by-inode matches).
NAME_OK: it at least ends with the original parent-directory/file name.
Junk: output bytes that match no original at all.

PARTIAL files are compared against the original (--orig ROOT) block by
block when given: "partial_bytes_ok" counts 4 KiB blocks that are correct.

usage: evaluate.py GT.tsv LOST.list OUTDIR [--json out.json] [--orig ROOT]
LOST.list: relpaths (one per line) that the scenario destroyed; "-" = all.
"""
import hashlib, json, os, sys
from concurrent.futures import ThreadPoolExecutor

def sha(path, limit=None):
    d = hashlib.sha256(); left = limit
    with open(path, "rb") as f:
        while True:
            n = 1 << 20 if left is None else min(1 << 20, left)
            if n == 0: break
            b = f.read(n)
            if not b: break
            d.update(b)
            if left is not None: left -= len(b)
    return d.hexdigest()

def main():
    gt_path, lost_path, outdir = sys.argv[1:4]
    jout = sys.argv[sys.argv.index("--json") + 1] if "--json" in sys.argv else None
    oroot = sys.argv[sys.argv.index("--orig") + 1] if "--orig" in sys.argv else None
    gt = {}
    # newline="\n": file names may contain "\r", which universal-newline
    # mode would treat as a line break
    for line in open(gt_path, encoding="utf-8", errors="surrogateescape", newline="\n"):
        rel, size, h, ino = line.rstrip("\n").split("\t")
        if int(size) >= 0: gt[rel] = (int(size), h, int(ino))
    if lost_path == "-":
        lost = set(gt)
    else:
        lost = {l.rstrip("\n") for l in open(lost_path, encoding="utf-8", errors="surrogateescape",
                                              newline="\n")} & set(gt)
    by_ino = {gt[r][2]: r for r in lost}

    man = json.load(open(os.path.join(outdir, "manifest.json")))
    entries = [e for e in man["entries"] if os.path.isfile(os.path.join(outdir, e["file"]))]
    paths = [os.path.join(outdir, e["file"]) for e in entries]
    seen = set(paths)
    for sub in ("files", "raw", "cow_blocks"):
        root = os.path.join(outdir, sub)
        for dp, dn, fn in os.walk(root):
            for n in fn:
                p = os.path.join(dp, n)
                if p not in seen and not os.path.islink(p):
                    paths.append(p); seen.add(p)
                    entries.append({"file": os.path.relpath(p, outdir), "type": "?"})
    with ThreadPoolExecutor(8) as ex:
        sizes = [os.path.getsize(p) for p in paths]
        hashes = list(ex.map(sha, paths, chunksize=16))
    by_hash = {}
    for i, h in enumerate(hashes):
        by_hash.setdefault(h, []).append(i)

    want = {}  # sha -> list of lost relpaths
    for r in lost:
        want.setdefault(gt[r][1], []).append(r)
    status, path_ok, name_ok = {}, 0, 0
    def tail2(r):
        parts = r.split("/")
        return "/".join(parts[-2:])
    used_outputs = set()
    # tree path per inode-attributed output (duplicate-content files share a
    # hash, so the path is judged on the output carrying the file's inode)
    tree_of = {}
    for i, e in enumerate(entries):
        if e.get("ino") in by_ino and e.get("tree"):
            tree_of.setdefault(e["ino"], e["tree"])
    for r in lost:
        size, h, ino = gt[r]
        if h in by_hash:
            status[r] = "EXACT"
            used_outputs.update(by_hash[h])
            t = tree_of.get(ino, "")
            if not t:
                t = next((entries[i].get("tree", "") for i in by_hash[h]
                          if entries[i].get("tree")), "")
            if t and (t + "\0").endswith("/" + r + "\0"):
                path_ok += 1; name_ok += 1
            elif t and (t + "\0").endswith("/" + tail2(r) + "\0"):
                name_ok += 1
    # inode-attributed outputs for remaining files
    prefix_jobs = []
    for i, e in enumerate(entries):
        ino = e.get("ino")
        r = by_ino.get(ino)
        if r is None: continue
        used_outputs.add(i)
        if status.get(r) == "EXACT": continue
        if sizes[i] >= gt[r][0]: prefix_jobs.append((r, i))
        elif status.get(r) != "ZEROTAIL": status.setdefault(r, "PARTIAL")
    # estimated sizes: the original may be the output plus zero bytes up to
    # size_max (EOF unknown: true trailing zeros look like EOF padding)
    for i, e in enumerate(entries):
        r = by_ino.get(e.get("ino"))
        if (r is None or status.get(r) == "EXACT" or not e.get("size_estimated")
                or sizes[i] >= gt[r][0] or e.get("size_max", 0) < gt[r][0]):
            continue
        d = hashlib.sha256()
        with open(paths[i], "rb") as f:
            d.update(f.read())
        d.update(bytes(gt[r][0] - sizes[i]))
        if d.hexdigest() == gt[r][1]:
            status[r] = "ZEROTAIL"
            used_outputs.add(i)
    with ThreadPoolExecutor(8) as ex:
        res = list(ex.map(lambda j: sha(paths[j[1]], gt[j[0]][0]) == gt[j[0]][1], prefix_jobs))
    for (r, i), ok in zip(prefix_jobs, res):
        if status.get(r) == "ZEROTAIL":
            continue
        if ok and status.get(r) != "EXACT":
            status[r] = "PREFIX"
            t = entries[i].get("tree", "")
            if t and (t + "\0").endswith("/" + r + "\0"): path_ok += 1
            if t and (t + "\0").endswith("/" + tail2(r) + "\0"): name_ok += 1
        elif not ok:
            status.setdefault(r, "PARTIAL")
    partial_ok = partial_total = 0
    if oroot:
        for (r, i) in prefix_jobs:
            if status.get(r) != "PARTIAL": continue
            try:
                with open(os.path.join(oroot, r), "rb") as a, open(paths[i], "rb") as b:
                    while True:
                        x, y = a.read(4096), b.read(4096)
                        if not x: break
                        partial_total += len(x)
                        if x == y[:len(x)]: partial_ok += len(x)
            except OSError:
                pass
    counts = {k: 0 for k in ("EXACT", "PREFIX", "ZEROTAIL", "PARTIAL", "MISS")}
    bytes_ok = bytes_lost = 0
    for r in lost:
        s = status.get(r, "MISS"); counts[s] += 1
        bytes_lost += gt[r][0]
        if s in ("EXACT", "PREFIX", "ZEROTAIL"): bytes_ok += gt[r][0]
    junk = sum(sizes[i] for i in range(len(paths)) if i not in used_outputs)
    total_out = sum(sizes)
    n = max(len(lost), 1)
    rep = {"lost_files": len(lost), "lost_bytes": bytes_lost, **counts,
           "file_recall_exact": round(counts["EXACT"] / n, 4),
           "file_recall_usable": round((counts["EXACT"] + counts["PREFIX"]) / n, 4),
           "byte_recall_usable": round(bytes_ok / max(bytes_lost, 1), 4),
           "partial_bytes_ok": partial_ok, "partial_bytes": partial_total,
           "path_ok": path_ok, "name_ok": name_ok, "output_files": len(paths), "output_bytes": total_out,
           "unattributed_output_bytes": junk}
    print(json.dumps(rep, indent=1))
    if jout:
        json.dump({"summary": rep, "status": {r: status.get(r, "MISS") for r in sorted(lost)}},
                  open(jout, "w"), indent=0)

if __name__ == "__main__":
    main()
