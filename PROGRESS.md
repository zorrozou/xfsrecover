---
name: xfs_recover_progress
description: XFS deleted file recovery engine — implementation progress, test results, pending work
metadata:
  type: project
---

# XFS Recovery Engine (xfsrecover) — Progress as of 2026-06-04

## Overview

5-pass single-scan I/O architecture with 7 processing channels (C1-C7), dispatching blocks found in free space to appropriate recovery handlers.

## Architecture

```
Pass 1: AG headers (AGF/AGI/AGFL) — collect BNO/CNT/RMAP roots
Pass 2: Inode B+tree walk — C1 deleted inode classification
Pass 3: Free space BNO walk — magic dispatch to C2/C3/C6/C7
Pass 4: RMAP B+tree walk — reverse mapping dump (C5)
Pass 5: Journal scan — log record extraction (C4)
```

Output goes to `RECOVER/files/`, `RECOVER/symlinks/`, `RECOVER/xattr/`, `RECOVER/manifest.json`.

## Channel Status

| Channel | Status | What it does |
|---------|--------|-------------|
| C1 inode | Verified basic | Detects deleted inodes, 5 tiers (none/low/medium/high/unlinked), walks extent tree |
| C2 BMBT | Code exists, NOT tested | Orphan BMBT block extent extraction |
| C3 dir | **Verified** | Orphan directory block entry extraction, 50 entries detected correctly |
| C4 journal | Verified | Scans journal log area for records |
| C5 RMAP | Verified | Dumps rmap btree records to rmap_dump.txt |
| C6 carve | **Verified** | File signature carving (PDF %PDF, PNG \x89PNG) |
| C7 symlink | **Verified** | Symlink target path recovery from XFS_SYMLINK_MAGIC blocks |
| C7 xattr leaf | **Verified** | Local xattr name=value pairs from XFS_ATTR3_LEAF_MAGIC blocks |
| C7 xattr remote | **Verified** | Remote xattr values from XFS_ATTR3_RMT_MAGIC blocks |

## Source Files

```
db/recover.h              — Shared types, recovery_context_t, API declarations
db/recover_scan.c         — Main entry: run_recovery() dispatches 5 passes
db/recover_inode.c        — C1: inode classification + extent walk
db/recover_bmbt.c         — C2: BMBT block extent decoding
db/recover_dir.c          — C3: directory block entry extraction
db/recover_rmap.c         — C5: RMAP btree walk
db/recover_journal.c      — C4: journal scan
db/recover_carve.c        — C6: file signature table + detection
db/recover_attr.c         — C7: symlink + xattr leaf + xattr remote
db/recover_correlate.c    — Output module: RECOVER/ dir, manifest.json, file writing
```

## Test Scripts

| Script | Channels | What it tests |
|--------|----------|--------------|
| `testfw/tc67_carve_attr.sh` | C6, C7 | PDF+PNG carving, symlink, xattr leaf, xattr remote block injection |
| `testfw/tc3_dir.sh` | C3 | Directory block injection — creates real dir, captures block, re-mkfs, injects, verifies |
| `testfw/tc2_verify.sh` | C2 | BMBT verification (in progress) |
| `testfw/p0_baseline.sh` | All | Baseline FS scan |

## Test Methodology

All channel-specific tests use **deterministic block injection**:
1. mkfs fresh FS with `-m crc=1` on `/dev/vdb1`
2. Create dummy file + delete to initialize BNO tree
3. Inject synthetic blocks at AG 1 high agbno (well past metadata): `INJECT_FSB = AG_BLOCKS + N`
4. Run recovery, verify the injected block is detected

This avoids relying on mkfs data retention artifacts.

## Key Bug Fixes & Insights

### C7 symlink block layout (2026-06-04)
- `struct xfs_dsymlink_hdr` is **56 bytes**, not variable
- Layout: sl_magic(4) + sl_offset(4) + sl_bytes(4) + sl_crc(4) + sl_uuid(16) + sl_owner(8) + sl_blkno(8) + sl_lsn(8)
- **sl_bytes is at offset 8**, not offset 24
- Wrong Python layout caused `path_len=0`, triggering silent `if (path_len == 0) return 0;`

### C7 xattr leaf block layout (2026-06-04)
- `struct xfs_da3_blkinfo` is **56 bytes** (includes `__be64 owner` at offset 48)
- `struct xfs_attr3_leaf_hdr` starts at offset 56, total = 80 bytes
- Missing `owner` field caused 8-byte offset shift, making `count` read as 0
- count at offset 56, entries at offset 80

### C3 directory block extraction (2026-06-04)
- `xfs_bmap` output uses **tabs** for indent (not spaces)
- 50 files with moderate-length names produce single-block directory (XFS_DIR3_BLOCK_MAGIC = 0x58444233)
- Use `xfs_db -c "inode N" -c "p u3.bmx"` for reliable extent parsing: `0:[startoff,startblock,blockcount,flag]`
- More files (500+) creates B+tree node format (XFS_DA3_NODE_MAGIC), not useful for C3 test

### C6+C7 injection FSB calculation
- `AG_BLOCKS=$(xfs_db -c "p agblocks" ...)` — for vdb1 it's 655360
- `INJECT_BASE=$((AG_BLOCKS + 10000))` — AG 1, agbno 10000, guaranteed free
- Different offsets used per test script to avoid collision with prior-run artifacts:
  - tc67: agbno 10000 (PDF=10000, PNG=10001, symlink=10002, leaf=10003, remote=10004)
  - tc3: agbno 30000

### mkfs doesn't zero the device
- Blocks from previous test runs survive across mkfs
- C6/C7/C3 all find prior-run artifacts alongside injected blocks
- This is expected behavior and proves the scan works broadly

### be32_to_cpu on x86_64
- Performs byte swap (__swab32)
- XFS magic constants defined in big-endian
- `*(uint32_t*)buf` reads as LE, then be32_to_cpu swaps to get BE value for comparison

### On-disk structure synthesis
- **Must match exact C struct layout** including compiler padding and all fields
- Missing a single field (like `owner`) shifts all subsequent fields
- Always verify with `xxd -l N` to check hexdump matches expected layout

## Server Info

- Host: ubuntu@101.33.207.161
- Device: /dev/vdb1 (10G, 4 AGs, 655360 blocks/AG)
- Work dir: /mnt/work
- Source: /mnt/work/xfs_recover/
- Binary: /mnt/work/xfs_recover/db/xfsrecover
- Test scripts: /mnt/work/testfw/
- Test logs: /mnt/work/logs/
- Recovery output: /mnt/work/recover_out/

## Build & Deploy

```bash
# Build on server
ssh ubuntu@101.33.207.161 'cd /mnt/work/xfs_recover && make clean && make -j$(nproc) 2>&1 | tail -5'

# Sync a test script and run
rsync -avz testfw/tc67_carve_attr.sh ubuntu@101.33.207.161:/mnt/work/testfw/
ssh ubuntu@101.33.207.161 'cd /mnt/work && sudo bash testfw/tc67_carve_attr.sh 2>&1'
```

## Pending Work (ordered by priority)

1. **C2 BMBT test** — Create synthetic BMBT block with extent records, inject, verify C2 extracts them
2. **C1 dirty FS test** — Fill FS to 75%, delete some files, run recovery, verify C1 finds real deleted files
3. **Phase 8: Correlator** — Test C3 name→C1 inode correlation, verify manifest.json with real names
4. **Phase 9: Large scale** — Test on vdb2 (100G), vdb3 (500G), vdb4 (2T)
5. **C7 xattr with remote reference** — xattr leaf entry that points to a remote value block (more realistic than separate blocks)

## File Inventory

### Recovery source (all in db/)
- recover.h — master header, types, API
- recover_scan.c — scan engine, 5 passes
- recover_inode.c — C1 inode processing
- recover_bmbt.c — C2 BMBT processing
- recover_dir.c — C3 directory processing
- recover_rmap.c — C5 RMAP processing
- recover_journal.c — C4 journal processing
- recover_carve.c — C6 signature carving
- recover_attr.c — C7 symlink + xattr
- recover_correlate.c — output + manifest

### Test scripts (all in testfw/)
- tc67_carve_attr.sh — C6 + C7 combined (verified working)
- tc3_dir.sh — C3 directory (verified working)
- tc2_verify.sh, tc2_frag.sh, tc2_precise.sh — C2 tests (WIP)
- p0_baseline.sh — baseline scan
- lib_xfs_test.sh — shared test library

### Modified upstream files
- db/init.c — Replaced old disk_traverse() with run_recovery()
- db/Makefile — Added recover_*.c to build
- Makefile — Added aclocal include path
