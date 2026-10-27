# 开发历程

> 以下为历史实施记录。2026-10 审查修正了 NREXT64 布局、FSB 地址和 journal 解释等问题；旧覆盖率与 PASS 不能证明当前正确性。当前行为见 [审查报告](audit-2026-10.md)。

xfsrecover 的演进按时间线分四个阶段：里程碑功能建设（M0–M11）、重构抽离（refactor R1–R6）、改进轮（improvement R1–R14）、召回率改进轮（2026-06 的 R1–R3）。
每阶段的逐 commit 细节、覆盖率与回归记录见 `docs/archive/`（历史快照，原样保留）。

## 阶段一：里程碑功能建设（M0–M11）

| 里程碑 | commit | 主要成果 |
|---|---|---|
| M0 | — | 测试基础设施（lib/common.sh, run_all, mkfs profile, size matrix, audit_recall） |
| M1 | `764ff4d` | dinode_verify · NREXT64 · freed-inode 扫描 · CLI flags |
| M2 | `610159d` | sparse holemask · AGFL 扫描 · `-J` flag |
| M3 | `4c146b3` | bb_owner 全通路归属（BMBT/dir3/attr3）+ RMAP 孤儿 dispatch |
| M4 | `1212c85` | sf-dir / sf-symlink LOCAL 解析 + path-tree 合成 |
| M5 | `447205a` | journal cycle data 还原 + CIL 状态机 + DEXT→C1 注入（**首次 sha256 一致**） |
| M6 | `4aa0ef5` | dir3 LEAF/LEAFN/NODE/FREE magic + 多块 carving + extent dedup |
| M7 | `afd9d8c` | refcountbt walk + RMAP OWN_COW staging dump |
| M8 | `e36dc4d` | progress 上报 + per-pass checkpoint + CLI 工程化 |
| M9 | `8704b98` | G1 纯靠 RMAP 反向重建 BMBT（**inode 物理损坏 sha256 一致**） |
| M11 | — | journal-aware inode field replay（LSN > on-disk 时用 journal 字段覆盖） |

期间的关键决策（来自原 PLAN，归档于 `docs/archive/PLAN.md`）：

- **M9 G2/G3 不独立实现**：dir_repair / findparent 的等价能力已在 M3（dir3 owner）+ M4（path-tree）+ M6（LEAF/NODE magic）落地，M9 只做 G1 这个独家价值。
- **B5 parent pointer 推迟**：Ubuntu 24.04（kernel 6.8 + xfsprogs 6.6）不支持 `-n parent=1`，需 6.13+。
- **E2 realtime subvolume 推迟**：需 rt 设备硬件。
- **F1/F2 IO 性能优化不做**：fio 实测 vdb1 单线程 4K pread 仅 24 MB/s 是真实瓶颈；M8 落地 checkpoint 续跑缓解长时任务，批量 pread / io_uring 等真正大盘瓶颈触发再做。

M5 之前 Pass 5 journal scan 在含活跃 RMAP 的 FS 上会 segfault（靠 `-J` 绕过），根因是 cycle data 未还原 + CIL 状态机解码错误，M5 修复后不再可重现。完整调研见 `docs/archive/m5-journal-bug-todo.md`。

## 阶段二：重构抽离为独立项目（refactor R1–R6）

仓库起源是 xfsprogs 6.10 的 fork。重构目标是把 xfsrecover 从中抽成独立、可单独编译测试的工程。三种种策略抉择（详见 `docs/archive/refactor-plan.md`）：

- **D1 依赖系统 libxfs**：仓库最小，但跨发行版 `-lxfs` 包差异大、CI 麻烦。
- **D2 vendor xfsprogs 子集（采纳）**：固定版本、跨发行版一致、OS xfsprogs 过老时仍可用。
- **D3 完全去 libxfs 化**：零外部依赖，但需移植 ~2000 LoC、风险高。

走 **D2**。`nm -u` 闭包分析（`docs/archive/db-min-deps.md`）确认产品代码实际只用到 **9 个 libxfs API**（`libxfs_init/buftarg_init/mount/sb_from_disk/readbufr/putbuf/purgebuf`、`libxfs_bmbt_disk_get_all`、`xfs_inobt_btrec_to_irec`、`xfs_bmbt_maxrecs`、`xfs_sb_version_haslazysbcount`），`db/<topic>.c` 49 个文件的闭包为 **0**（init.c 对 `type_set_tab_crc/spcrc` 的唯一引用可删，`xlog_recover_do_trans` 用 3 行 stub 内联）。

执行进度（每阶段 checkpoint tag，可单独回退；详见 `docs/archive/refactor-progress.md`）：

| 阶段 | 净 LoC | Tag |
|---|---:|---|
| R1.2 init.c 死代码清理（8 孤岛函数 + 6 全局） | −371 | `refactor-R1.2-checkpoint` |
| R1.3 db/ 闭包压缩（CFILES 63→14，删 96 文件） | −22,964 | `refactor-R1.3-checkpoint` |
| R2 删 16 个无关工具/库子目录 | −70,016 | `refactor-R2-checkpoint` |
| R3 autotools → meson（构建 ~30s→~6s） | −2,481 | `refactor-R3-checkpoint` |
| R3+ cleanup（debian/doc/man/po/tools/logs + unused 头） | −47,562 | `refactor-cleanup-checkpoint` |
| R4 testfw 现代化（env-var 驱动 / cases 入 git / local-run.sh loopback） | +1,830 | `refactor-R4-checkpoint` |
| R5 manpage / CHANGELOG / 命名收尾 | — | ⬜ 待办 |
| R6 D3 自包含（可选，长期） | — | ⬜ 待办 |

累计净减约 **141,500 LoC**（fork 初约 140K 工具树 → 现仅保留 ~7.5K 产品代码 + 必需的 vendored libxfs/libfrog/libxlog，代码量明细见 `project-structure.md`）。回退命令：`git reset --hard refactor-R{x}-checkpoint`。

## 阶段三：改进轮（improvement R1–R14）

承接用户 2026-06 的四项指令（force/raw 恢复、DB drop 场景、V4 兼容、跨内核特性）。逐轮（详见 `docs/archive/improvement-progress.md`）：

| 轮 | commit | 内容 |
|---|---|---|
| R1 | `a1dc34a` | `-F` force / raw 设备恢复：坏 SB 时构造最小 V4 SB、跳过 `libxfs_mount`、只跑 Pass 7+8。重格式化 / 异种 FS / SB 损坏场景可恢复 |
| R2 | `3cab5ed` | 数据库 drop 签名：InnoDB `.ibd`（FSP_SIZE 精确长度）、Lucene、PostgreSQL WAL（`0xD1xx`）+ heap（`0x2004`） |
| R3 | `4adfc73` | V4 pre-CRC 兼容审计：修 pgwal 假阳性（端序）+ V4+ftype 目录项 entsize |
| R4 | `367c322` | 跨内核特性检测：NREXT64/PROJID32/INOBTCNT/BIGTIME/NEEDSREPAIR 识别 + 未知位告警 + 优雅降级 |
| R5 | — | 覆盖率评估：db/ **82.8%**（函数 93.1% / 分支 61.4%），诚实记录硬缺口（journal CIL item-walk / synthesize_tree 等） |
| R6 | — | 合入 master |
| R7 | `a792b53` | inobt 多层（≥3 层）B+tree 递归修复，避免大 fs inode chunk 漏扫 |
| R8 | `77b26f0` | G2 physscan 用 `dinode_get_nextents()` 正确读 NREXT64 extent 数 |
| R9 | `2802704` | G2 对 V4 fs 的 V2 inode 用物理位置推导 ino（V2 无 `di_ino` 字段） |
| R10 | — | 实测 MariaDB 运行中 DROP TABLE → C1 经残留 extent map 恢复 `.ibd` |
| R11 | — | 格式感知精确长度 carve（PDF/ZIP/PNG/JPG/GIF/BMP 终止符 + exact_bytes） |
| R12 | — | rm-crash 场景 + 视频签名（mp4 ftyp / mkv EBML） |
| R14 | — | M5 journal DEXT 重组：rm-* 场景从 23% → **100% FULL**（journal 区 sync/umount 后物理保留 DEXT） |

R14 是关键突破——发现 XFS journal 的 DEXT 记录在 sync/umount 后**物理保留在日志区**（仅逻辑释放），M5 扫描日志区即可读到，使 clean rm + clean umount 不再是 0% 召回天花板。

## 阶段四：召回率改进轮（2026-06，R1–R3）

在真实数据集（vde 100G XFS，21.6 GiB / 166,642 文件，与 vdb1 基准 sha256 全量对比）上做的迭代式召回率优化。规则：每轮严格"只升不降"，全部通过。

| 轮 | commit | 改动 | file recall | byte recall |
|---|---|---|---:|---:|
| 基线 | — | 原始工具 | 81.69% | 87.10% |
| R1 | `fc73183` | mp4 ISO-BMFF 按真实长度雕刻（`length_fn` 跨块 pread box 头求和）+ rpm 签名 | 81.73% | **91.60%** |
| R2 | `e37c408` | zip/pdf 雕刻上限 4MiB/1MiB → 256MiB/128MiB（带终止符格式原来被 cap 截断） | 81.73% | **91.88%** |
| R3 | `03fb000` | 修 BMBT 遍历 realloc 内存泄漏 + jinj 桶 4096→65536（正确性，字节级无回退） | 81.73% | 91.88% |

要点：
- **R1 mp4**：原 mp4 carve 续读循环上限 4MiB、无长度检测 → 大视频只能切出 4MiB 前缀。新增 `length_fn` 从 ftyp 起跨块解析顶层 box 头（ftyp/moov/mdat/…）按各 box size 求和，精确 sizing 多 GiB 文件（只读少量 box 头）。mp4 召回 454/512 → **511/512**。
- **R2 zip/pdf**：带终止符（EOCD / %%EOF）的格式原本 `max_blocks` 卡在 4MiB/1MiB，大文件续读不到终止符 → 截断。放开上限后 pptx 4/6 → **6/6**。
- **R3**：`recover_inode.c` 的 extent 数组 realloc 失败会泄漏旧 buffer + 留悬空指针；改用临时变量。`recover_journal.c` 的 jinj 桶固定 4096 会静默丢弃繁忙 fs 上 ino #4097+ 的 journal 快照。

**剩余不可恢复项的取证**（同次全盘扫描 + 连续性校验确认是物理极限，非工具 bug）：

| 文件 | 大小 | 结论 |
|---|---|---|
| 知足.mp4 | 358 MB | 从其 ftyp 偏移读 358 MB，sha 不符 → 已碎片化，extent 丢失 |
| 3× QClaw.dmg | 0.61 GiB | 起始字节是 zlib 头（`78 da`，与所有 gz 同，无法定向）；koly 尾部结构体无总大小字段 |
| kernel src.rpm | 138 MB | 连续可恢复，但 RPM payload 是压缩 cpio、无干净结束标记 |
| 18× 巨型 .h | 136 MB | AMD 驱动头文件无签名；起始"匹配"是共享版权头 → inode 已被复用 |

完整的逐轮对比 JSON 与不可恢复分析脚本见测试服 `/data3/xfsrecover/rounds/`（环境信息见 `internal.md`）。

## 覆盖率与回归基线

- db/ 行覆盖率 **82.8%**（gcovr，3 单测 + 36 注入用例 + cov 二进制）。>95% 对恢复工具不现实：journal CIL item-walk、synthesize_tree、bmdr-root-leaf 等是硬缺口（需特定多级 btree / 损坏场景 / orphaned dir block 触发）。
- 回归用例数随阶段增长（28 → 29 → 36 注入 + 3 单测），分散在各阶段记录中，不统一标榜单一营销数字。
