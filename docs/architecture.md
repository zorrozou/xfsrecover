# 技术架构

> 当前正确性约束与验证见 [2026-10 审查](audit-2026-10.md)，历史设计不能替代该报告。

本文是 xfsrecover 内部实现的权威设计文档：扫描调度、恢复通道、元数据归属、以及 XFS 盘上结构参考。
用户向的功能与用法见 `README.md`；开发历程见 `development.md`。

## 核心设计决策：一次扫描，多路分发

工具对磁盘做 **8 遍 I/O pass**，每遍服务于不同的恢复路径。Pass 1–6 走 XFS 元数据（BNO / RMAP / journal / refcountbt），Pass 7–8 是不依赖元数据的物理兜底。

```
Pass 1: AG 头部
        每 AG 读 AGF + AGI + AGFL → 收集 unlinked list / BNO·CNT·RMAP root
        + 扫描 AGFL 块按 magic 分发 (BMBT/Dir/Symlink/Attr)
Pass 2: Inode B+tree 遍历 (inobt)           → C1 主力恢复
        跟 inobt 走已分配 inode chunk → 判定删除 → 遍历 extent tree
        + LOCAL format (sf-dir / sf-symlink 内嵌数据) 解码
Pass 3: 空闲块扫描 (BNO btree) ★ 主要 I/O   → magic 分发
        跟 BNO btree 走所有 free extent，每块按 magic 分发:
          BMAP/BMA3 → C2    XD2D/XDD3/XDB2/XDB3 → C3
          XSLM → C7 symlink    ATTR_LEAF/XARM → C7 xattr
          无 magic → C6 文件签名 carving
Pass 4: RMAP B+tree (V5 only)               → C5 + 孤儿块 dispatch
        每个 INODE owner 反查 inobt: inode 已消失 → 孤儿块 → magic dispatch
Pass 4.5: refcountbt walk                   → reflink 共享段 + CoW staging dump
Pass 5: Journal (独立环形区)                → C4
        iclog cycle data 还原 + CIL 状态机解码 (DEXT/DBROOT/DDATA)
        + 按 generation + commit LSN 输出 C4 独立候选
Pass 6: RMAP→BMBT extent 重建 (G1)          → 兜底拯救物理损坏 inode
Pass 7: 全盘 dinode magic 扫描 (G2)         → 捞 inobt-forgotten + journal-buffer 残留
Pass 8: 全盘连续非 0 段聚合 (G4)            → photorec 风格兜底，无签名约束
                │
        ┌───────┴───────┐
        │  Correlator   │  合并 / 去重 / 命名 / path-tree 合成
        └───────┬───────┘
                │
        RECOVER/ + manifest.json
```

### 为什么 BNO + RMAP ≈ 全盘扫描

全盘扫描能发现所有孤儿块，但要读每个块（含大量仍在使用、不需恢复的块）。BNO 引导扫描只读空闲块、省 I/O，但有盲区：**文件系统损坏时，某些块在 BNO 中仍标记为"已分配"，但其 owner inode 已丢失**。RMAP（每个已分配块 → owner 的反向映射）正好填补这个盲区。

| 场景 | BNO 覆盖 | RMAP 覆盖 |
|---|---|---|
| 正常误删除（块回收到空闲池） | ✓ | ✗（已不在 RMAP） |
| 文件系统损坏（inode 丢失，块仍标记已分配） | ✗（BNO 以为已分配） | ✓（块在 RMAP，owner inode 不存在） |

合并覆盖 ≈ 全盘扫描效果，但 I/O 量远小（10G/75% 满的 FS：全扫 ~2.6M 块 vs BNO+RMAP ~0.65M 块 + RMAP 记录数）。Pass 7/8（G2/G4）再补一层不依赖任何元数据的物理兜底，覆盖 clean rm + clean umount 这种元数据被 XFS 主动清空的场景。

## 恢复通道

| 通道 | 模块 | 说明 |
|---|---|---|
| C1 | recover_inode.c | inobt 遍历，5 级删除置信度，extent map 提取 + LOCAL fork 解码（含 sf-dir / sf-symlink） |
| C2 | recover_bmbt.c | 孤儿 BMBT 块识别 + `bb_u.l.bb_owner` 反向归属到原 inode |
| C3 | recover_dir.c | data block + LEAF/LEAFN/NODE/FREE 全 magic 识别 + `dir3.owner` 提取 |
| C4 | recover_journal.c | iclog 循环数据还原 + DEXT/DBROOT/DDATA 解码 + C1 流程注入 |
| C5 | recover_rmap.c | 全 AG rmapbt walk + INODE 孤儿 dispatch + 重建 BMBT |
| C6 | recover_carve.c | 文件签名雕刻（详见下节） |
| C7 | recover_attr.c | symlink 目标 + V4/V5 attr leaf + remote xattr + `da3_blkinfo.owner` 归属 |
| D2 | recover_refcount.c | refcountbt walk + reflink 共享段 + CoW staging dump |
| G1 | recover_repair.c | 纯靠 RMAP 反向重建 BMBT extent map（inode 物理损坏兜底） |

## C6 文件签名雕刻

`recover_carve.c` 用一张 `file_sig_t` 表描述每种格式：magic + 偏移 + 上限 + 可选的 `validate` / `total_blocks` / `exact_bytes` / `term_fn` / `length_fn` 回调。

- **终止符格式**（pdf `%%EOF`、zip EOCD、png IEND、jpg FFD9、gif 0x3B）：`term_fn` 返回块内文件结束字节偏移，carve 写 `[0,end)` → 精确 sha256 匹配。
- **头部长度格式**（BMP 头部 size、RIFF、SQLite page-count、InnoDB FSP_SIZE）：`total_blocks` / `exact_bytes` 从头部读出精确长度，ftruncate 到精确字节。
- **多块头解析格式**（mp4 ISO-BMFF）：`length_fn` 跨块 pread 顶层 box 头（ftyp/moov/mdat/…），按各 box 声明 size 求和，精确 sizing 多 GiB 文件（只读少量 box 头，不读 payload）。
- **数据库签名**（lucene `0x3fd76c17`、InnoDB `.ibd` page0、PostgreSQL WAL `0xD1xx`、PG heap `0x2004`）：带 `validate` 严格校验，避免 4 字节 magic 在 100GiB 盘上 ~23 次随机碰撞造成的假阳性。

当前支持的签名：elf, png, jpg, gif, bmp, pdf, zip, gz, bz2, sqlite, tiff, riff, 7z, mp4, mkv, rpm, lucene, innodb, pgwal, pgheap。

## 元数据归属

每个恢复出来的文件在 manifest 中带 `ino` 字段，按通道来源不同：

| 通道 | ino 来源 |
|---|---|
| C1 / C4 | 直接读 inode 自身的 `di_ino` |
| C2 | BMBT 块的 `bb_u.l.bb_owner` |
| C3 | `xfs_dir3_data_hdr.hdr.owner` |
| C5 | RMAP 的 `rm_owner` |
| C7 | attr3 leaf 的 `xfs_da3_blkinfo.owner` |

通过 `dir_entries[]` + `parent_ino` 链合成 `tree/<path>/<file>` 软链结构。

## reflink / refcount 感知

- 识别 refcountbt 中 `refcount > 1` 的共享段
- CoW staging 段（`rc_startblock` 高位标志）单独 dump 到 `cow_blocks/`
- 跨通道（C1/C2/C6）`claimed[]` 区间集去重，防止同一物理段输出多份

## G2 / G4 物理兜底设计

详见专题文档 `g2-g3-g4-physscan.md`。要点：

- **G2 (Pass 7)**：全盘按 inode-size 对齐槽位扫 `0x494E` dinode magic，校验 magic+version+UUID+`di_ino` 自一致。捞 inobt 遗忘的 chunk、journal 区残留的 INODE-CORE buffer 副本。`-P` 关闭。
- **G4 (Pass 8)**：4MiB chunk 顺序 pread，跟踪连续非 0 块 run，16 连续 0 块为段边界，段无上限。**不依赖任何签名**，任何连续数据都输出到 `raw/`。`-X` 关闭。

默认 `-P -X` 都关闭（即 G2/G4 都跑）；加 `-P -X` 等价于回到 M11 之前仅元数据恢复的行为。

## XFS V5 结构大小参考

合成/解析盘上结构时必须匹配精确的 C struct 布局（含编译器填充）。漏掉单个字段（如 owner）会导致后续所有字段偏移错误。

| 结构 | 大小 | 关键偏移 |
|---|---|---|
| `xfs_dsymlink_hdr` | 56 | sl_magic @0, sl_bytes @8 |
| `xfs_da3_blkinfo` | 56 | magic @8, `__be64 owner` @48 |
| `xfs_attr3_leaf_hdr` | 80 | count @56, entries @80 |
| `xfs_attr3_rmt_hdr` | 56 | rm_magic @0, 值 @56 |
| `xfs_dir3_data_hdr` | 64 | blk_hdr 48 + best_free[3] 12 + pad 4 |
| `xfs_dinode` | 176 | di_nextents @76, di_flags2 @120, di_ino @152, di_uuid @160 |

## Magic 常量速查

| Magic | 值 | 通道 | 说明 |
|---|---|---|---|
| `XFS_SYMLINK_MAGIC` | 0x58534c4d | C7 | symlink remote block |
| `XFS_ATTR3_LEAF_MAGIC` | 0x3bee | C7 | V5 attr leaf（偏移 8, 16bit） |
| `XFS_ATTR_LEAF_MAGIC` | 0xfbee | C7 | V4 attr leaf |
| `XFS_ATTR3_RMT_MAGIC` | 0x5841524d | C7 | V5 attr remote value |
| `XFS_DIR3_BLOCK_MAGIC` | 0x58444233 | C3 | V5 单块目录 |
| `XFS_DIR3_DATA_MAGIC` | 0x58444433 | C3 | V5 多块目录 |
| `XFS_IBT_MAGIC` | 0x494e4254 | — | inobt btree |
| dinode | 0x494e ('IN') | G2 | 全盘扫描的 dinode magic |

## 确定性块注入测试方法

所有通道测试避免依赖 mkfs 残留数据：mkfs 干净 FS → mount 写 dummy → sync/rm/umount（初始化 BNO tree）→ 计算 `AG_BLOCKS + offset`（AG 1 高 agbno，远在元数据之后）→ `dd` 注入合成块 → 跑 xfsrecover 验证对应通道检测到。不同通道用不同 offset，避免前次残留碰撞。详见 `testing.md`。

> 注：`be32_to_cpu` 在 x86_64 执行字节交换。XFS magic 定义为大端，`*(uint32_t*)buf` 读为 LE 后 `be32_to_cpu` 交换为 BE 用于比较。mkfs 不会清零设备，前次运行的块会跨 mkfs 存活——扫描既找注入块也找历史残留属于预期。
