#!/usr/bin/env python3
"""
G5 audit with multi-fingerprint partial match.

Fingerprint format (tab-separated):
  ino  position  size  fp_sha1  full_sha256  path

Strategy:
  1. Build inverted index: { fp_sha1 → [(ino, position, size, full_sha256, path), ...] }
     Multiple positions per ino: first / last / mid
  2. For each segment, walk every 4K offset, compute SHA1 of that block
  3. If SHA1 matches a fingerprint, record a "candidate hit" (which position)
  4. For each ino:
     - If "first" position hit AND full SHA256 verifies → MATCH
     - Else if any position hit → PARTIAL (data exists but not contiguously
       recoverable as whole file)
     - Else → MISS

Output:
  ino  size  full_sha256  tier_or_path  verdict  details
"""
import hashlib
import os
import sys
import time
import collections
from pathlib import Path

if len(sys.argv) != 4:
    print("usage: audit_multifp.py <fp.txt> <raw_dir> <audit_tsv>", file=sys.stderr)
    sys.exit(2)

FP_FILE = Path(sys.argv[1])
RAW_DIR = Path(sys.argv[2])
AUDIT_TSV = Path(sys.argv[3])

BLOCK = 4096

# Load fingerprints
fp_map = {}  # fp_sha1 -> [{ino, position, size, full_sha, path}, ...]
items = {}   # ino -> {size, full_sha, path}
with open(FP_FILE) as f:
    for line in f:
        parts = line.strip().split("\t")
        if len(parts) < 6: continue
        ino, position, size, fp_sha1, full_sha, path = parts
        ino = int(ino); size = int(size)
        rec = {"ino": ino, "position": position, "size": size,
               "full_sha": full_sha, "path": path}
        fp_map.setdefault(fp_sha1, []).append(rec)
        items[ino] = {"size": size, "full_sha": full_sha, "path": path}

print(f"Loaded {sum(len(v) for v in fp_map.values())} fingerprints across {len(items)} files",
      file=sys.stderr)

segs = sorted(RAW_DIR.glob("seg_*.bin"))
total_size = sum(p.stat().st_size for p in segs)
print(f"Segments: {len(segs)} ({total_size/(1024**3):.1f} GB)", file=sys.stderr)

# Pass 1: scan every 4K of every segment, record fingerprint hits
# Per ino, track which positions hit (first/last/mid) → set of (path, offset)
hits = collections.defaultdict(lambda: collections.defaultdict(list))
# hits[ino][position] = [(seg_path, offset), ...]

t0 = time.time()
total_blocks = 0
for seg_idx, seg_path in enumerate(segs):
    seg_size = seg_path.stat().st_size
    with open(seg_path, "rb") as f:
        offset = 0
        while offset < seg_size:
            block = f.read(BLOCK)
            if not block or len(block) < BLOCK:
                break
            total_blocks += 1
            fp = hashlib.sha1(block).hexdigest()
            recs = fp_map.get(fp)
            if recs:
                for r in recs:
                    hits[r["ino"]][r["position"]].append((seg_path, offset))
            offset += BLOCK
    if (seg_idx + 1) % 50 == 0:
        elapsed = time.time() - t0
        progress_gb = sum(p.stat().st_size for p in segs[:seg_idx+1]) / (1024**3)
        print(f"  scanned {seg_idx+1}/{len(segs)} segs ({progress_gb:.1f}/{total_size/(1024**3):.1f} GB, "
              f"{progress_gb*60/max(elapsed,1):.1f} GB/min)",
              file=sys.stderr, flush=True)

elapsed = time.time() - t0
print(f"Pass 1 done: {total_blocks} blocks scanned in {elapsed:.1f}s, "
      f"hits across {len(hits)} inos", file=sys.stderr)

# Pass 2: for each ino, classify
# - MATCH: first hit + full sha256 verifies
# - PARTIAL: any hit but not full match
# - MISS: no hit at all
results = {}  # ino -> (verdict, details)
for ino, info in items.items():
    h = hits.get(ino)
    if not h:
        results[ino] = ("MISS", "")
        continue

    # Try MATCH first: any (seg, offset) where "first" hit verifies full sha
    match_at = None
    if "first" in h:
        for seg_path, offset in h["first"]:
            seg_size = seg_path.stat().st_size
            if offset + info["size"] > seg_size: continue
            # Verify full sha256
            sha = hashlib.sha256()
            remaining = info["size"]
            with open(seg_path, "rb") as f:
                f.seek(offset)
                while remaining > 0:
                    chunk = f.read(min(remaining, 4 * 1024 * 1024))
                    if not chunk: break
                    sha.update(chunk)
                    remaining -= len(chunk)
            if sha.hexdigest() == info["full_sha"]:
                match_at = (str(seg_path), offset)
                break

    if match_at:
        results[ino] = ("MATCH", f"{match_at[0]}@{match_at[1]}")
        print(f"  MATCH ino={ino} {Path(info['path']).name} at {Path(match_at[0]).name}@{match_at[1]}",
              file=sys.stderr, flush=True)
        continue

    # Otherwise PARTIAL — list which positions hit
    positions = sorted(h.keys())
    detail = "+".join(positions)
    counts = "|".join(f"{p}:{len(h[p])}" for p in positions)
    results[ino] = ("PARTIAL", f"hits={detail} ({counts})")
    print(f"  PARTIAL ino={ino} {Path(info['path']).name} positions={detail}",
          file=sys.stderr, flush=True)

# Write TSV
with open(AUDIT_TSV, "w") as f:
    f.write("ino\tsize\torig_sha\tpath\tverdict\tdetails\n")
    for ino, info in items.items():
        verdict, details = results[ino]
        f.write(f"{ino}\t{info['size']}\t{info['full_sha']}\t{info['path']}\t"
                f"{verdict}\t{details}\n")

# Summary
match = sum(1 for v, _ in results.values() if v == "MATCH")
partial = sum(1 for v, _ in results.values() if v == "PARTIAL")
miss = sum(1 for v, _ in results.values() if v == "MISS")
total = len(items)
print(f"\n=== Summary ===", file=sys.stderr)
print(f"  total = {total}, MATCH = {match}, PARTIAL = {partial}, MISS = {miss}",
      file=sys.stderr)
print(f"  full-recall = {match*100//max(total,1)}%, "
      f"any-hit = {(match+partial)*100//max(total,1)}%", file=sys.stderr)

def tier_of(p):
    for t in ("T0_64B", "T1_1K", "T2_4K", "T3_64K", "T4_1M", "T5_16M",
              "T6_256M", "T7_1G", "T8_4G"):
        if t in p: return t
    if "sparse_1G" in p: return "T_SPARSE_1G"
    if "sparse_10G" in p: return "T_SPARSE_10G"
    if "fragmented" in p: return "T_FRAG_512M"
    return "?"

print("\n=== By tier ===", file=sys.stderr)
tiers = {}
for ino, info in items.items():
    t = tier_of(info["path"])
    rec = tiers.setdefault(t, [0,0,0,0])  # tot, match, partial, miss
    rec[0] += 1
    v, _ = results[ino]
    if v == "MATCH": rec[1] += 1
    elif v == "PARTIAL": rec[2] += 1
    elif v == "MISS": rec[3] += 1

for t, (tot, m, p, ms) in sorted(tiers.items()):
    print(f"  {t:<15} tot={tot:2d}  MATCH={m:2d}  PARTIAL={p:2d}  MISS={ms:2d}  "
          f"full={m*100//tot}%  any={(m+p)*100//tot}%", file=sys.stderr)

print(f"\nAudit: {AUDIT_TSV}", file=sys.stderr)
