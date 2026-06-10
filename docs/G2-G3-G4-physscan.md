# G2 / G3 / G4 — 物理扫描兜底

> **状态**: ✅ 已实现
> **完成日期**: 2026-06-10
> **Commits**: `3c04528` (G2), `125ff5f` (G4 v1), `7261897` (G4 8GB), 当前 (G4 unlimited)

## 背景

M1-M11 的所有恢复路径都依赖 XFS metadata（inobt / journal / RMAP / refcountbt），但 XFS 设计上 `xfs_inode_uninit()` 删除时**会清空 inode 字段**，clean rm + clean umount 后这些 metadata 全部失效。

**关键观察**：XFS 删除时**不会清零数据 extent** — 只是把这些块标记为 free，物理字节原封不动留在盘上，直到下次 alloc 覆盖。

G2/G3/G4 是按物理签名/段聚合的兜底扫描，受 photorec / scalpel / CloudSysTech disk_traverse 思路启发，但更激进：

- **G2 (Pass 7)**: 全盘按 isize 槽位扫 dinode magic
- **G3 (recover_carve.c)**: C6 carve 取消签名约束（part of G4 design）
- **G4 (Pass 8)**: 全盘连续非 0 段聚合

## G2: 全盘 dinode magic scan (Pass 7)

`db/recover_physscan.c`:
- 顺序读全盘，按 isize-aligned 槽位检查 0x494E 'IN' magic
- 校验 magic + version + UUID + di_ino 自一致
- 跳过已被 Pass 2-6 恢复过的 ino
- 处理 EXTENTS / LOCAL fork（BTREE 跳过避免 IO 风暴）
- Sanity bound 防止 startblock/blockcount > device_size 触发垃圾输出

**适用场景**：journal 物理区残留的 INODE-CORE buffer dump、已被 inobt 遗忘的 chunk 残留字节、mkfs/old-fs residue

**vdb3 实测**：clean rm + clean umount 场景下找到 4 个 inode 但都是 mode=0 零字节残留 — 验证了 xfs_inode_uninit 真的把 inode magic 清零。**G2 在 dirty FS 场景才有真实价值**。

## G4: 连续非 0 段聚合 (Pass 8)

`db/recover_segscan.c`:
- 全盘 4 MB chunk pread 顺序扫描
- 跟踪连续非 0 块 run，整段输出
- 16 连续 0 块为段边界（容忍 sparse hole）
- 段最大无上限（zero-gap 自然切分），最小 4 KB
- 输出 `RECOVER/raw/seg_AG{n}_off{startblk}_len{N}.bin`
- **不依赖任何文件签名** — 任何二进制都输出
- 新增 `-X` 标志禁用 G4

### 设计 vs C6 签名 carving

C6 只识别 13 种已知签名（PDF/JPG/ZIP/...），对随机 binary blob、数据库 page、源代码、压缩段等无法识别。**G4 不带签名约束**，把所有连续数据原样输出，让用户自行后处理（file/binwalk/grep/strings）。

### XFS allocator 行为支持 G4

- `allocsize` 默认 16 MB → 中小文件单 extent 连续
- delayed allocation → page cache 攒一波再 alloc，物理连续
- near-allocation → 后续 extent 紧邻前一个
- 实测大文件常单 extent，碎片文件也常 ≤ 几个大段

## 验证：vdb3 500GB clean rm + clean umount

测试矩阵：9 size tier × 2 reps + sparse 1G/10G + 4 fragmented 512M = **24 files / ~21 GB**。
工具运行 ~80 min（Pass 1-8 含 G4 unlimited），audit 用 multi-fingerprint inverted index ~10 min。

### 总召回率：18/24 MATCH (75%) + 2/24 PARTIAL (83% any-hit)

| Tier | 文件大小 | MATCH | PARTIAL | MISS | full% | any% |
|---|---|:---:|:---:|:---:|:---:|:---:|
| T0_64B | 64 B | 0 | 0 | 2 | 0% | 0% |
| T1_1K | 1 KB | 0 | 0 | 2 | 0% | 0% |
| **T2_4K** | **4 KB** | **2** | 0 | 0 | **100%** ✅ | 100% |
| **T3_64K** | **64 KB** | **2** | 0 | 0 | **100%** ✅ | 100% |
| **T4_1M** | **1 MB** | **2** | 0 | 0 | **100%** ✅ | 100% |
| **T5_16M** | **16 MB** | **2** | 0 | 0 | **100%** ✅ | 100% |
| **T6_256M** | **256 MB** | **2** | 0 | 0 | **100%** ✅ | 100% |
| **T7_1G** | **1 GB** | **2** | 0 | 0 | **100%** ✅ | 100% |
| **T8_4G** | **4 GB** | **2** | 0 | 0 | **100%** ✅ | 100% |
| **T_FRAG_512M** | **512 MB × 4** | **4** | 0 | 0 | **100%** ✅ | 100% |
| T_SPARSE_1G | 2×1KB in 1G hole | 0 | **1** | 0 | 0% | **100%** ⭐ |
| T_SPARSE_10G | 8×1MB in 10G hole | 0 | **1** | 0 | 0% | **100%** ⭐ |

## 关键发现

1. **clean rm + clean umount 不再是 0% 召回率天花板**
   - 之前: 0% / 24
   - 现在: **75% / 24** (G4 + multi-fingerprint audit)

2. **碎片文件 100% 召回**
   - XFS allocator 即使在 delete + 重新 alloc 后，仍倾向把同一文件的 extent 放在一起
   - 4 个 fragmented 512MB 文件全部 sha256 一致恢复
   - 你之前的判断"XFS 总是优先把大文件 block 放在一起"得到实测验证

3. **大文件 100% 召回（包括 4GB）**
   - G4 取消段上限后，单个 4GB 文件能在单段内被找到
   - audit 中第二个 4G 文件位于 seg_AG0_off0_len26217440.bin@7015219200（offset 7GB 内）

4. **sparse 文件 PARTIAL hit**
   - sparse 文件的物理 chunks（1KB / 1MB）都被 G4 段捞出
   - 但因为是离散的小段，audit 识别为多个 PARTIAL 而非 MATCH
   - 每个 chunk 实际上是有用数据，用户后处理可以拼回

5. **<= 1KB 小文件 0% — 物理极限**
   - 4 KB 物理块容纳了 64 个 64B 文件 + padding
   - 删除后该 4K 块的字节模式与原 fingerprint 不一致
   - 要救需要 inode 元数据 — XFS 已清

## CLI 标志

```
-P    跳过 Pass 7 G2 (全盘 dinode magic 扫描)
-X    跳过 Pass 8 G4 (连续段聚合扫描)
```

默认两者都开启，组合 -P -X 等价于回到 M11 之前的行为。

## 性能成本

vdb3 500GB 实测：

| 阶段 | 时长 | 数据量 |
|---|---|---|
| Pass 1-6 (M1-M9) | ~33 min | 500 GB read |
| Pass 7 G2 (-P 可关) | ~36 min | 500 GB read |
| Pass 8 G4 (-X 可关) | ~32 min | 500 GB read + 113 GB write |
| **合计 G4 unlimited** | **~80 min** | **1.5 TB read + 113 GB write** |

G4 输出磁盘占用：与盘上非零数据总量相当（~21% of device 在测试中）。生产部署需要 working dir 至少有 device size 的 2-3x 空间。

## 与 CloudSysTech disk_traverse 对比

| 维度 | CST 版本 | 当前 G2+G4 |
|---|---|---|
| 扫描方式 | 顺序读全盘按 magic 找 inode | G2 (含 magic 扫) + G4 (连续段聚合) |
| 是否过滤 alive/deleted | 不过滤 — 所有匹配都输出 | G2 ino dedup（避免重复输出已恢复的）|
| 数据 extent 处理 | 按 inode 字段读 | G4 不依赖任何 metadata |
| **clean rm 场景** | 0% 用户文件（活文件被算"恢复"） | **75% sha256 一致**（真实恢复）|
| 实施复杂度 | 742 行单文件 | M1-M11 + G2 + G4 多模块 |

## 已知边界 case

- **inode size < bsize 的小文件**: 单个 4K 块容纳多文件，删除后无法分隔
- **真正 fragment 跨 AG 大文件**: 跨段 + zero-gap 切分可能漏掉中间 chunk
- **磁盘占用**: G4 输出可能占 device size 的 20%+ 空间

## 测试用例

- `testfw/cases/M11/tc_G4_v3.sh` — 完整 vdb3 测试 + 多 fingerprint 捕获
- `testfw/cases/M11/audit_multifp.py` — 多 fingerprint 审计工具

## 相关代码

- `db/recover_physscan.c` — G2 全盘 dinode 扫描
- `db/recover_segscan.c` — G4 连续段聚合
- `db/recover_scan.c` — Pass 7/8 集成
- `db/init.c` — `-P` / `-X` flag

## 推迟项

- **多 fingerprint 物理位置区分**: 当前 G5 fingerprint 在 4K block 维度，不能区分子块文件位置，留待将来
- **跨段 fragment 重组**: 当用户文件物理碎片跨多个 G4 段时，目前只能 PARTIAL hit；需要 inode metadata 反推（dirty FS / journal-aware 才有可能）
