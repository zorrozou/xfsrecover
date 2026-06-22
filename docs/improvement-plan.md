# xfsrecover 改进计划

> **状态**: 📌 规划完成，逐步执行中
> **创建日期**: 2026-06-23
> **测试服务器**: ubuntu@175.178.72.227（Ubuntu 24.04 / kernel 6.8 / xfsprogs 6.6），可用盘 `vdb`(100G) + `vdc`(500G)
> **执行进度**: 见 `docs/improvement-progress.md`
> **远端**: https://git.woa.com/zorrozou/xfs_recover.git

## 1. 目标

在现有 M0–M11 + G2/G4 恢复引擎基础上：

1. 修复当前代码中的真实 bug（构建、inobt 多层遍历、`-F` 强制模式失效等）。
2. 强化各种内核版本下 XFS 盘上格式的兼容性（V4 pre-CRC、V5 CRC、parent pointer、bigtime、metadata dir 等）。
3. 全面覆盖不同文件丢失场景：误删除、文件系统损坏（SB 损坏 / 被 `mkfs` 重新格式化 / 被格式化成其他文件系统）、数据库运行中 drop（MySQL InnoDB、Elasticsearch Lucene）。
4. 每一步独立完成：服务器单元测试 + 回归测试 + 完整功能测试，代码覆盖率 > 95% 才进入下一步；每步单次 commit 并 push。

## 2. 现状审计（2026-06-23）

### 2.1 构建（S0 候选）
- `db/` 14 个 `.c` / 5738 LoC；meson 构建。
- **Bug**：`include/xfs.h` 用 `<xfs/linux.h>`、`<xfs/xfs_types.h>`、`<xfs/xfs_fs.h>` 引入头文件，但 `meson.build` 没有生成统一的 `xfs/` 公共头目录（xfsprogs `make install` 才会做这步）。之前在 101.33.207.161 上能编，是因为该机装了 `xfslibs-dev`，由系统 `/usr/include/xfs/` 兜底。新测试服 175.178.72.227 未装 `xfslibs-dev`，`meson compile` 在 `xfs.h:9` 报 `xfs/linux.h: No such file or directory`。
- **结论**：所谓"自包含 vendored 构建"实际依赖系统头，是可移植性 bug。

### 2.2 入口 / CLI（`init.c`）
- **Bug**：SB magic != `XFS_SB_MAGIC` 时打印 `"Use -F to force a read attempt."` 并 `exit`，但 **`-F` 从未被解析**，`force` 恒为 0。→ 工具对"SB 损坏 / 被重格式化为其他 FS"的盘直接退出，物理扫描（G2/G4）根本没机会跑。这是最高优先级的场景缺口。
- `progname`、`x`、`cur_agno` 等 extern 依赖 libxfs/libxcmd 全局；可接受。
- 版本字符串仍是 `"xfsrecover (M8)"`，应更新。

### 2.3 扫描引擎（`recover_scan.c`）
- **Bug**：`scan_ag_inodes()` 的 inobt 内部节点分支（518–614 行）只读一层子节点，且只处理 `bb_level == 0` 的子块；若 inobt 超过 2 层（大 AG / 海量 inode），深层叶子记录被静默跳过 → 漏恢复。对照 `walk_bno_tree()` 是正确递归的，二者不一致。
- Pass 3 逐块 `pread` 扫空闲块（已知 ~24 MB/s 性能瓶颈，F1/F2）。
- AGFL 扫描已区分 V4/V5（`has_crc`），正确。
- 稀疏 inode（holemask）处理在叶子/内部两条路径重复实现，应抽公共函数。

### 2.4 通道层
- `recover.h` 中 `recover_repair_rmap_to_bmbt` 重复声明两次（227 / 231 行）。
- 各通道大量 `malloc` 无对应 `free`（manifest 字符串等），长任务内存增长；需审计。
- M11 journal replay 依赖 V3 inode 的 `di_lsn`；V4 FS 无 LSN，行为更激进（已记录，可接受）。

### 2.5 场景覆盖缺口
| 场景 | 现状 | 缺口 |
|---|---|---|
| 误删除（clean rm + clean umount） | G4 物理段兜底，83% any-hit | 已较好 |
| 误删除（dirty / crash） | M5 journal + M9 RMAP G1 | 已较好 |
| SB 损坏 / 被 `mkfs` 重格式化为 XFS | **直接 exit**，无法恢复 | **S2 修复** |
| 被格式化为其他 FS（ext4 等） | **直接 exit** | **S2 + G2/G4 强制裸扫** |
| MySQL InnoDB 运行中 drop `.ibd` | 通用删除路径，无签名感知 | **S4 加 InnoDB/MyISAM 签名** |
| ES 集群运行中 drop Lucene 段 | 通用删除路径 | **S4 加 Lucene `.cfs/.cfe/.si` 签名** |
| V4 pre-CRC XFS | 部分 magic 处理（dir2/attr leaf V4） | **S3 全面审计** |
| parent pointer / bigtime / meta dir | 未检测，可能误判 | **S5 检测+降级** |
| 大盘性能（500G+） | Pass3/G2/G4 逐块读 | **S6 批量 pread** |

## 3. 拆分步骤

每步：本地改码 → rsync 到服务器 → meson 带 gcov 构建 → 单元测试 + 回归（`run_all.sh`）+ 该步功能测试 → lcov 覆盖率 > 95% → 单步 commit → push → 写进度文档。

### S0 — 构建自包含 + 覆盖率地基
- 修 `meson.build`：构建期生成统一 `xfs/` 公共头目录（拷贝 `include/*.h` + `libxfs/*.h` 到 `<builddir>/xfs_inc/xfs/`，加入 include_directories），脱离系统 `xfslibs-dev`。
- meson 加 `b_coverage:true` 选项与 `coverage` target（gcov + lcov）。
- 修 `init.c`：解析 `-F` force 标志（为 S2 铺路，本步只接入 flag，不改变非 force 行为）。
- 清理 `recover.h` 重复声明。
- **验收**：干净服务器（无 xfslibs-dev）`meson setup build && meson compile -C build` 成功；`run_all.sh` 全 PASS；输出 lcov 报告。

### S1 — inobt 多层 B+tree 递归修复
- 重写 `scan_ag_inodes()` 内部节点分支为真递归（参考 `walk_bno_tree`）；抽稀疏 holemask 判定为公共 helper。
- 单元测试：构造 >2 层 inobt 的大 inode 数 FS（vdb 100G，数百万 inode），验证不漏 chunk。
- 回归：`run_all.sh` 全 PASS；覆盖率 > 95%。

### S2 — 强制 / 裸设备恢复模式（重格式化 & SB 损坏）
- `-F` force：SB magic 非法时不再 exit；构造最小 `xfs_mount`（用默认 blocksize/inodesize 或扫第一个 AGF 推断），跳过依赖 SB 的结构化 Pass（1/2/3/4/4.5/5/6），直接跑 G2（Pass 7 全盘 dinode magic）+ G4（Pass 8 连续段聚合）+ C6 签名雕刻。
- 加 `-a <agcount> -b <blocksize> -i <inodesize>` 覆盖参数（推断失败时手动指定）。
- 场景测试：vdc 上 mkfs.xfs → 写数据 → `mkfs.ext4` 覆盖 → `xfsrecover -F`，验证 G4 能捞出连续数据段；mkfs.xfs 重格式化（同位）→ 验证 G2 残留 dinode 捞取。
- 回归 + 覆盖率 > 95%。

### S3 — V4 pre-CRC 兼容性审计
- 全通道审计 V4：dinode verify（无 CRC/UUID）、BMBT `XFS_BMAP_MAGIC`、dir2 非 CRC、attr leaf V4、AGFL V4、symlink remote V4。逐处补齐。
- 测试：`mkfs.xfs -m crc=0` vdb 上跑全套，V4 专用用例。
- 回归 + 覆盖率 > 95%。

### S4 — 数据库运行中 drop 场景增强
- C6 签名扩展：InnoDB `.ibd`（fil_page 0x4c454147? fil_hdr）、MyISAM、ES Lucene（`.cfs/.cfe/.si/.liv`）、PostgreSQL 堆页。多块跟踪与终止符。
- 场景测试：vdc 起 MySQL，写大表 → `DROP TABLE`（不 stop mysqld）→ `xfsrecover -F -r -s`，audit 召回率。
- 回归 + 覆盖率 > 95%。

### S5 — 跨内核特性兼容
- 启动时探测 SB feature flags：`parent_ptr`、`bigtime`、`needextszgen`、`metadata dir`。检测到不支持特性时降级 + 告警，不崩溃。
- parent pointer：能读则用（B5），不能读则跳过。
- 测试：尽可能构造（kernel 6.8 限制内）+ 用 `xfs_db` 改 SB flag 模拟。
- 回归 + 覆盖率 > 95%。

### S6 — 大盘批量 pread 性能
- Pass 3 / G2 / G4 改批量 pread（4MB buffer）或 io_uring iodepth≥32；保留逐块语义。
- 基准：vdc 500G，对比优化前后 Pass 3 时长（目标 ≥5×）。
- 回归 + 覆盖率 > 95%。

### S7 — 内存与鲁棒性收尾
- 审计全通道 `malloc`/`free` 配对；边界检查（短读、巨值）；`recover_progress`/checkpoint 在 force 裸扫路径正确。
- 回归 + 覆盖率 > 95%。

## 4. 测试与覆盖率门禁

- 单元测试：每个新功能/修复配 `testfw/cases/` 下用例（沿用现有 helper）。
- 回归：`bash testfw/run_all.sh` 必须 0 regression。
- 完整功能：对应场景端到端 sha256 召回率验证。
- 覆盖率：`meson setup build -Db_coverage=true && meson compile -C build && ... && ninja -C build coverage`（lcov），`db/recover_*.c` 行覆盖率 > 95%。
- 任一项不达标不进入下一步、不 push。

## 5. 执行节奏

- 工作流：本地（macOS）改码 + git commit + push；rsync 源码到 175.178.72.227 `/mnt/work/xfs_recover/`；服务器构建 + 测试 + 覆盖率。
- 每步完成后更新 `docs/improvement-progress.md`（中文），记录：改了什么、测试结果、覆盖率、commit sha。
- 单步确认后 push 到 `master`。
