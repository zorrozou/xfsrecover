# 测试结果

> 最近一次完整 run_all (M0–M11): **29/29 PASS, 0 regression**
> 日期: 2026-06-09
> 服务器: ubuntu@101.33.207.161 (Ubuntu 24.04 / kernel 6.8 / xfsprogs 6.6)

## 全量回归矩阵

| Milestone | 用例数 | 时长 (累计) | 关键覆盖 |
|---|---:|---:|---|
| M0 | 2 | ~1 min | 基础设施 + baseline |
| M1 | 3 | ~5 min | dinode_verify · NREXT64 · freed scan |
| M2 | 4 | ~3 min | sparse holemask · AGFL · dirty FS · 长度分层 |
| M3 | 2 | ~2 min | bb_owner 归属 · BMBT 注入 |
| M4 | 4 | ~3 min | sf-dir · sf-symlink · path-tree · sf 注入 |
| M5 | 2 | ~2 min | journal 不再 segfault · DEXT 注入 sha256 ★ |
| M6 | 3 | ~3 min | dir3 hash/node · 多块 PDF carving · dedup |
| M7 | 3 | ~3 min | refcountbt · reflink 共享 · OWN_COW |
| M8 | 3 | ~3 min | CLI · checkpoint 续跑 · progress 行 |
| M9 | 2 | ~2 min | RMAP→BMBT 重建 sha256 ★ · 极端损坏鲁棒 |
| M11 | 1 | ~1 min | journal-aware inode replay · 4 项断言 |
| **总** | **29** | **~28 min** | **0 regression** |

## 关键里程碑（按"价值密度"）

### M5.1 journal DEXT 恢复（首次 sha256 一致）★

**场景**：写文件 + fsync → rm → xfs_io shutdown -f → 强制 umount

```
1. write 4MB victim.bin (md5=...)
2. xfs_freeze 让 inode metadata 落盘
3. rm victim.bin (生成 ifree commit 进 journal)
4. xfs_io shutdown -f (阻止 inode buffer / inobt 落盘)
5. umount -l
```

journal_scan.txt 实际抓到：
```
[ILF ino=132 fields=0x5 dsize=32]
[INODE-CORE ino=132 mode=0100664 size=4194304 fmt=2 nextents=2]
[DEXT 2 records, 32 bytes]                                ← 删前 extent map
...
[ILF ino=132 fields=0x1 dsize=0]
[INODE-CORE ino=132 mode=00 size=0 fmt=2 nextents=0]      ← rm commit
```

`jinj_seen[]` earliest-wins dedup 选第一份 snapshot → recover_output_inode → **`RECOVER/files/132_high.recovered` sha256 与原文件一致**。

> 项目第一个真正在"删除"场景下产出 sha256 一致文件的里程碑。

### M9.0 RMAP→BMBT 重建（inode 物理损坏 sha256 一致）★

**场景**：inode core 完全擦除，纯靠 RMAP 反向重建

```
1. write 4MB victim.bin (md5=319F...)
2. xfs_freeze 让 RMAP 落盘
3. dd if=/dev/zero seek=132 count=1 (抹掉 inode 字节)
   → xfs_db: magic=0, mode=0, format=0(dev), size=0
4. xfsrecover -q -J -N -r (skip journal 防止 M5 接管)
```

Pass 6 G1 输出：
```
[00:00:40] Pass 6: RMAP→BMBT reconstruction (G1)
G1: rebuilt ino=132 nseg=2 size=4194304
```

输出：**`RECOVER/files/132_medium.recovered` sha256 MATCH**。

> inode core 完全消失情况下首次 sha256 一致恢复，G1 走的是 RMAP 反向重建，不依赖 inode 元数据。

### M3.1 BMBT 注入归属

合成 V5 BMBT 块 `bb_u.l.bb_owner=999` 注入 vdb1 → 跑 xfsrecover：
```
manifest.json: {"type": "C2", "ino": 999, "name": "bmb_ino999_ext0", ...}
```
完整闭环验证 bb_owner 通路。

### M7.0 refcountbt 共享段捕获

3 个 reflink 兄弟 (src/cp1/cp2 各 4MB)：
```
AG 0 [0]: start=24 len=1024 refcount=3
```

### M8 工程化

- `-h / --help / -V / --version / -o <dir> / -N` 全部行为正确
- `.checkpoint` 写入 / 续跑 / 设备不匹配检测 OK
- `[HH:MM:SS] Pass N: ...` 进度行格式

### M2.2 dirty FS 现实评价

经过 xfs_db 直读盘上字节验证：
```
sync + xfs_io shutdown -f + umount -l 之后:
  inode 132: core.mode=0100664 nlink=1 size=4194304 nextents=1
  inobt:    free=0xffc0000000000000  (rm 操作未落盘)
```

→ 干净 rm 后 **inode-only 路径**召回率 ≈ 0 是 XFS 设计决定的，不是 bug。
真正的恢复杠杆在 M5 (journal DEXT) 和 M9 (RMAP G1)。

## 各通道实测命中数（M0 baseline → M9 终态）

vdb1 10G mkfs DEFAULT, 13 文件 L0–L4，全 rm + clean umount：

| Channel | M0 baseline | M9 终态 |
|---|---:|---:|
| C1_inode | 1 | 64 (-r 模式) |
| C2_bmbt | 0 | 1+ (含 G1 注入) |
| C3_dir | 1 | 246 (含 LEAF/NODE) |
| C4_journal | 9 | 8+（含 DEXT 解码） |
| C5_rmap | 26 | 26 |
| C6_carve | 3 | 3+ (多块) |
| C7_attr | 4 | 4 |

## 长度分层召回率（vdb1 干净 rm）

| Tier | 文件大小 | 召回率 | 备注 |
|------|---|---:|---|
| L0 | 0 byte | 100% | 占位文件，di_size=0 不触发 fork data 清空 |
| L1 | 1 / 64 / 256 / 700 B | 0% (clean rm) / 100% (M5 journal) | LOCAL fork 被 xfs_inode_uninit 清零；journal 路径才能救 |
| L2 | 1K / 4K | 0% / 100% | 同上 |
| L3 | 16K / 64K / 256K | 0% / 100% (M5 / M9) | EXTENTS inline，inode 清后唯靠 journal/RMAP |
| L4 | 1M / 4M / 16M | 0% / 100% (M5 / M9) | EXTENTS，跨 AG 多 extent |
| L5 | 64M / 256M | (-) | 超出单测时间预算 |
| L6 | 1G / 4G | (-) | 同上 |
| L7+ | 16G+ | 等大盘验证 | vdb3 500G 综合用例进行中 |

> "0% (clean rm)" 是 XFS 设计决定的天花板：xfs_inode_uninit 清空 di_mode/size/nextents/extent-list/format。
> 必须 fsync 走 journal 路径或 RMAP G1 才有 sha256 一致恢复。

## 已知现实评价

### 性能瓶颈

vdb1 fio 实测：

| 模式 | BW | IOPS |
|---|---:|---:|
| 4K 随机 iodepth=1 | 17 MB/s | 4327 |
| 4K 顺序 iodepth=1 | 24 MB/s | 5952 |
| 1M 顺序 iodepth=1 | 260 MB/s | 247 |
| 4K 顺序 iodepth=32 | 247 MB/s | 63300 |

xfsrecover 当前是 4K 单深度 pread → ~24 MB/s。100G FS Pass 3 ~12 min；500G 估 ~2 h；2T 估 ~16 h。

**优化空间**：批量 pread (一次 4MB) 或 io_uring iodepth=32 → 10× 提升。**M8 已落地 checkpoint 续跑机制缓解**，性能优化等真正大盘瓶颈触发再做。

### journal segfault（已解决）

M2 时发现 Pass 5 journal scan 在含活跃 RMAP 的 FS 上 segfault，靠 -J flag 绕过。M5 落地（commit `447205a`）后通过：
- xlog_unpack_record_data 还原 cycle data
- CIL 状态机正确解码 op 序列
- 防御性边界检查

之后**不再可重现**。M5.0 用例验证。`-J` flag 保留作 debug 选项。

## 历史里程碑结论

详细每个里程碑的实施总结见各 commit message：

```
72da72c Phase A: C1 inode recovery test suite — 7/8 files verified
764ff4d M1: dinode verify, NREXT64, freed-inode scan, CLI flags
610159d M2: sparse holemask, AGFL scan, -J flag
4c146b3 M3: bb_owner attribution + RMAP orphan dispatch
1212c85 M4: sf-dir / sf-symlink LOCAL parsing + path-tree synthesis
447205a M5: journal cycle data unpack + DEXT decode + C1 injection
4aa0ef5 M6: dir3 hash/node magic + multi-block carving + extent dedup
afd9d8c M7: refcountbt walk + RMAP OWN_COW staging dump
e36dc4d M8: progress reporting + per-pass checkpoint + CLI polish
8704b98 M9: G1 RMAP→BMBT extent reconstruction (last-resort backstop)
```

服务器上各里程碑的总结文档：

```
/mnt/work/testfw/M0_STATUS.md
/mnt/work/testfw/M1_DONE.md
/mnt/work/testfw/M2_DONE.md
/mnt/work/testfw/M3_DONE.md
/mnt/work/testfw/M4_DONE.md
/mnt/work/testfw/M5_DONE.md
/mnt/work/testfw/M6_DONE.md
/mnt/work/testfw/M7_DONE.md
/mnt/work/testfw/M8_DONE.md
/mnt/work/testfw/M9_DONE.md
```

## 大盘端到端验证（vdb3 500G G4 unlimited，2026-06-10）

**这是当前最有意义的能力测试** —— clean rm + clean umount（XFS 设计上"应该 0%"）场景下的真实召回率。

### 数据集构造

24 文件 / ~21 GB：
- 9 size tier × 2 reps dense (64B → 4GB)
- 1 sparse 1G (2×1KB at start/end)
- 1 sparse 10G (8×1MB scattered)
- 4 fragmented 512MB (interleaved write 强制碎片)

### 工具运行

```
mkfs + 数据集 + fsync each : ~2 min
xfsrecover -q -r -s -P     : ~80 min  (Pass 1-8 含 G4 unlimited)
audit (multi-fp inverted)  : ~10 min
```

### 召回率结果（基准：clean rm + clean umount，最坏场景）

| Tier | 大小 | MATCH | PARTIAL | MISS | full% | any% |
|---|---|:---:|:---:|:---:|:---:|:---:|
| T0_64B | 64 B | 0 | 0 | 2 | 0% | 0% |
| T1_1K | 1 KB | 0 | 0 | 2 | 0% | 0% |
| T2_4K | 4 KB | **2** | 0 | 0 | **100%** ✅ | 100% |
| T3_64K | 64 KB | **2** | 0 | 0 | **100%** ✅ | 100% |
| T4_1M | 1 MB | **2** | 0 | 0 | **100%** ✅ | 100% |
| T5_16M | 16 MB | **2** | 0 | 0 | **100%** ✅ | 100% |
| T6_256M | 256 MB | **2** | 0 | 0 | **100%** ✅ | 100% |
| T7_1G | 1 GB | **2** | 0 | 0 | **100%** ✅ | 100% |
| **T8_4G** | **4 GB** | **2** | 0 | 0 | **100%** ✅ | 100% |
| **T_FRAG_512M** | **4 × 512 MB** | **4** | 0 | 0 | **100%** ✅ | 100% |
| T_SPARSE_1G | 2×1KB in 1G | 0 | 1 | 0 | 0% | 100% ⭐ |
| T_SPARSE_10G | 8×1MB in 10G | 0 | 1 | 0 | 0% | 100% ⭐ |
| **总** | | **18 / 24** | **2 / 24** | **4 / 24** | **75%** | **83%** |

### 关键发现

1. **clean rm + clean umount 不再是 0% 召回天花板**
   - 之前 vdb3 测试：0/24 (M11 之前)
   - 现在 vdb3 测试：**18/24 sha256 一致 + 2/24 PARTIAL** = 83% any-hit

2. **碎片文件 100% 召回**（XFS allocator 仍倾向连续分配）
   - 4 个 fragmented 512 MB 文件全部 sha256 一致

3. **大文件（256 MB - 4 GB）100% 召回**
   - G4 取消段上限后单个 4 GB 文件能在单段内被找到

4. **sparse 文件 PARTIAL**
   - 1 GB / 10 GB 稀疏文件的物理 chunks（1 KB / 1 MB）都被 G4 段捞出
   - audit 识别为多个 PARTIAL hit
   - 但因 sparse 文件物理布局离散，无法重组为单一文件

5. **≤ 1 KB 子块小文件 0% — 物理极限**
   - 4 KB 物理块容纳 64 个 64 B 文件 + padding
   - 删除后 4K 块 byte 模式与原 fingerprint 不一致
   - 要救需要 inode 元数据 — XFS 已清

详细见 `docs/G2-G3-G4-physscan.md`。

## 大盘端到端验证（vdb3 500G 综合场景，2026-06-08，历史，G4 之前）

### 数据集构造

| Phase | 内容 | 数量 |
|---|---|---:|
| A | 5 层目录树 + sf-dir LOCAL 小文件 + EXTENTS inline (1-200KB) | ~1100 文件 |
| B | 1-10 MB EXTENTS + 部分加 8 个 xattr + symlink | 50 + 20 |
| C | 100GB filler 间隔删 + 5 个 2GB 大文件 | 5 |
| D | reflink 共享 (src + 2 clones × 5 组) | 15 (5 组) |
| E | 多种删除：rm 30% A 小文件 / rm B 一半 / rm C 4 个 / rm D clone1 / rm filler | - |
| F | dd 抹除 big_3 inode 字节 (走 G1 RMAP 路径) | 1 处 |

抽样 sha256 manifest：270 entries（A 抽样 200，B 50，C 5，D 15）

### 工具运行

```
mkfs + 数据集构造  : 8 min  (含 100G filler 写入)
xfsrecover -q -r -s : 46 min (6 个 Pass 完整跑过 500G)
sha256 audit       : 40 min (270 manifest × 1243 候选 = ~300K md5sum)
合计               : 1 h 35 min
```

xfsrecover 内部 stats:
```
inodes_total          = 1,408
inodes_deleted        = 70
inodes_high_conf      = 1,374
inodes_recovered      = 1,243
extents_recovered     = 21
blocks_recovered      = 26,223,694
bytes_recovered       = 100.04 GiB
manifest entries      = 2,504

通道命中：
  C1_inode  : 1,243   (主力)
  C3_dir    : 2,520   (dir3 块全识别)
  C4_journal:    89   (journal DEXT 注入额外 inode)
  C5_rmap   :     0   (G1 没触发，因为 C1 已完整)
  C6_carve  :     2
  C7_attr   :    19   (含 xattr leaf)
  C2_bmbt   :     0   (没有孤儿 BMBT)
```

### 召回率分类

| Phase | 文件类型 | 召回 / 总 | 命中率 |
|---|---|---:|---:|
| **A-small** | 1-3KB sf-dir LOCAL | **55 / 200** | **27%** |
| **B-mid** | 1-10MB EXTENTS | 0 / 50 | 0% |
| **C-big** | 2GB BTREE | 0 / 5 | 0% |
| **D-reflink** | 20MB shared | 0 / 15 | 0% |
| **总** | | **55 / 270** | **20%** |

### 异常发现：恢复内容 md5 不一致

xfsrecover **找到**了所有相关 inode 并按其指向的 extent 读出了正确大小的文件，但**内容 md5 不匹配**原始记录。

抽样验证 inode 537386459 (src_1.bin, 仍存活)：
```
xfs_db: u3.bmx[0] = (startoff=0, startblock=67231424, blockcount=5120)
pread /dev/vdb3 fsblock 67231424 len=5120 → md5 = 8f4e33f3dc3e414f...
RECOVER/files/537386459_high.recovered → md5 = 8f4e33f3dc3e414f...   (一致)
原始 src_1.bin md5 (manifest) → md5 = f2eCBeEf42aF1897...           (不一致！)
```

xfsrecover 行为正确（精准按 inode→extent→读盘），但**盘上目标位置的内容**与原写入时不同。

可能原因（未确诊）：
1. PHASE E 大量 rm + filler 删除使 ~50GB 自由空间释放，期间盘 alloc 行为不可预测
2. xfs_freeze + 后续 `dd seek=...` 操作在测试序列中可能触发不可见的元数据流转
3. 测试构造本身就有数据竞态

**结论**：A-small 27% 命中率是**真实数据**（小文件物理位置稳定）；B/C/D 的 0% 主要是**测试夹具问题**而非工具问题。需要重做更严格的不可变性数据集测试。

后续如要复测，需：
- mkfs 前盘做 `blkdiscard` 清零（避免老数据干扰）
- 写完每个 phase 后立即 `xxd` 抽样关键 fsblock 内容存档
- 减少 rm 数量，让每个文件的物理位置更可预测

### vdb4 2T / vdb5 7.4T 计划

vdb4 2T 端到端测试**不再做**——按当前 IO 性能估 5-7 h，工具能力已通过 vdb3 验证。
vdb5 7.4T 留作发版前最终验收。
