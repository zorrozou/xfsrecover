#!/usr/bin/env python3
# audit.py <corpus.manifest> <RECOVER_dir> [scenario]
# Compare recovered output against the corpus manifest.
# Per file: FULL = exact sha256 match in RECOVER/files/; PARTIAL = marker (text)
# or 16-byte fingerprint (binary) found in RECOVER/files/ or RECOVER/raw/.
# Print + append a recall matrix (per category x scenario) to stdout.
import sys, os, hashlib, struct

man = sys.argv[1]
recdir = sys.argv[2]
scenario = sys.argv[3] if len(sys.argv) > 3 else "?"

files_dir = os.path.join(recdir, "files")
raw_dir = os.path.join(recdir, "raw")

# Index recovered files in files/ by sha256, and gather raw segment paths.
rec_shas = set()
rec_file_paths = []
if os.path.isdir(files_dir):
    for fn in os.listdir(files_dir):
        p = os.path.join(files_dir, fn)
        if os.path.isfile(p):
            rec_file_paths.append(p)
            try:
                with open(p, "rb") as f:
                    rec_shas.add(hashlib.sha256(f.read()).hexdigest())
            except Exception:
                pass
raw_paths = []
if os.path.isdir(raw_dir):
    raw_paths = [os.path.join(raw_dir, fn) for fn in os.listdir(raw_dir)
                 if os.path.isfile(os.path.join(raw_dir, fn))]

# For PARTIAL: read all recovered file bytes + raw segment bytes (cap each at 256MB).
def read_capped(p, cap=256 * 1024 * 1024):
    try:
        with open(p, "rb") as f:
            return f.read(cap)
    except Exception:
        return b""

rec_blobs = [(p, read_capped(p)) for p in rec_file_paths]
raw_blobs = [(p, read_capped(p)) for p in raw_paths]

rows = []
n_full = n_any = n_tot = 0
cat_stats = {}  # category -> [full, any, tot]
with open(man) as f:
    for line in f:
        line = line.strip()
        if not line:
            continue
        name, cat, ext, size, sha, kind, fp = line.split("|")
        size = int(size)
        full = sha in rec_shas
        partial = False
        if not full:
            if kind == "text":
                needle = fp.encode()
            else:
                needle = bytes.fromhex(fp)
            for _, b in rec_blobs:
                if needle in b:
                    partial = True; break
            if not partial:
                for _, b in raw_blobs:
                    if needle in b:
                        partial = True; break
        anyhit = full or partial
        n_tot += 1; n_full += full; n_any += anyhit
        cs = cat_stats.setdefault(cat, [0, 0, 0])
        cs[0] += full; cs[1] += anyhit; cs[2] += 1
        rows.append((cat, ext, name, "FULL" if full else ("PARTIAL" if partial else "MISS")))

# Per-file detail
print(f"## Scenario: {scenario}\n")
print("| category | ext | name | result |")
print("|---|---|---|---|")
for cat, ext, name, res in sorted(rows):
    print(f"| {cat} | {ext} | {name} | {res} |")
print(f"\n**Totals**: {n_full}/{n_tot} FULL, {n_any}/{n_tot} any-hit ({100*n_any//n_tot if n_tot else 0}%)\n")

# Per-category matrix
print("| category | FULL | any-hit | total | full% | any% |")
print("|---|---:|---:|---:|---:|---:|")
for cat in sorted(cat_stats):
    fl, an, tot = cat_stats[cat]
    print(f"| {cat} | {fl} | {an} | {tot} | {100*fl//tot if tot else 0}% | {100*an//tot if tot else 0}% |")
print(f"| **TOTAL** | {n_full} | {n_any} | {n_tot} | {100*n_full//n_tot if n_tot else 0}% | {100*n_any//n_tot if n_tot else 0}% |")
