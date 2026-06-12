# 项目结构与现状

> 状态：refactor R1-R3 + cleanup 完成（commit 待）
> 工作分支：master
> 最近一次回归：28/28 PASS（`run_all_summary_20260611_142335.md`）

## 顶层目录树

```
xfs_recover/
├── README.md                ← 用户面向：特性 / 编译 / 使用 / 测试
├── PLAN.md                  ← 9 milestone 设计与实现蓝图（M0-M9）
├── TEST_RESULTS.md          ← 各 milestone 测试结果与召回率
├── meson.build              ← Meson 顶层构建（R3 替换 autotools）
├── .gitignore
├── LICENSES/                ← GPL-2.0 / LGPL-2.1 双重许可
│
├── db/                      ← xfsrecover 核心代码（5,234 LoC）
│   ├── meson.build          ← 二进制构建规则
│   ├── init.c               ← main + libxfs 引导（261 行）
│   ├── init.h               ← extern 全局
│   ├── recover.h            ← 公共类型 / API 声明
│   ├── recover_scan.c       ← Pass 1-8 总调度
│   ├── recover_inode.c      ← C1 inode 恢复
│   ├── recover_bmbt.c       ← C2 BMBT 块恢复
│   ├── recover_dir.c        ← C3 目录恢复
│   ├── recover_journal.c    ← C4 journal 恢复 + M11 replay
│   ├── recover_rmap.c       ← C5 rmapbt 反向映射 + M9 BMBT 重建
│   ├── recover_carve.c      ← C6 文件签名雕刻
│   ├── recover_attr.c       ← C7 扩展属性 + symlink
│   ├── recover_refcount.c   ← reflink / refcount (M7 D2)
│   ├── recover_repair.c     ← 恢复后输出 / 后处理
│   ├── recover_correlate.c  ← C1 与 journal 关联 / disk_lsn 跟踪
│   ├── recover_physscan.c   ← G2 全盘 dinode magic 扫描
│   └── recover_segscan.c    ← G4 连续非零段聚合
│
├── docs/                    ← 设计文档与里程碑归档
│   ├── refactor-plan.md     ← 重构总规划（D2→D3 路径）
│   ├── refactor-progress.md ← 重构执行进度（R1-R6 状态）
│   ├── db-min-deps.md       ← R1.3 闭包分析方法论
│   ├── M11-journal-replay.md
│   ├── G2-G3-G4-physscan.md ← 物理扫描兜底设计与实测
│   ├── M10-rmap-consistency.md  ← 待实现的 RMAP 校验设计
│   ├── M5_JOURNAL_BUG_TODO.md   ← 历史 segfault 调研
│   └── PROJECT_STRUCTURE.md ← 本文
│
├── testfw/                  ← 测试框架（28 个 milestone 用例 + M11 + Mall 全部入 git）
│   ├── run_all.sh           ← 统一回归驱动器（env-var 驱动）
│   ├── local-run.sh         ← 本机 loopback 测试入口（无需真盘）
│   ├── lib_xfs_test.sh      ← mkfs/mount/record/verify helpers
│   ├── lib/common.sh        ← 设备 tier、SIZE_MATRIX、case 框架
│   └── cases/
│       ├── M0/  M1/  M2/  M3/  M4/  M5/  M6/  M7/  M8/  M9/
│       │   (28 个 milestone 用例)
│       ├── M11/  (M11 journal replay + G4 vdb3 物理扫描)
│       └── Mall/ (vdb3 综合)
│
├── include/                 ← libxfs/libxlog/libfrog 共享头文件（32 个）
│   ├── platform_defs.h.in   ← 平台特性模板（meson sed 处理）
│   ├── xfs.h / xfs_inode.h / xfs_mount.h / xfs_trans.h ...
│   ├── libxfs.h / libxlog.h / libfrog.h / libxcmd.h
│   ├── linux.h              ← 由 xfs.h 通过 <xfs/linux.h> 引入
│   ├── cache.h / kmem.h / list.h / hlist.h / atomic.h ...
│   └── xfs_arch.h           ← 端序转换（be32_to_cpu 等）
│
├── libxfs/                  ← Vendored libxfs 静态库（45 .c + 40 .h）
│   ├── init.c / kmem.c / cache.c / rdwr.c / trans.c
│   ├── xfs_alloc.c / xfs_alloc_btree.c
│   ├── xfs_bmap.c / xfs_bmap_btree.c / xfs_btree.c
│   ├── xfs_dir2*.c (data/leaf/node/sf/block)
│   ├── xfs_attr*.c (leaf/remote)
│   ├── xfs_ialloc*.c / xfs_inode_buf.c / xfs_inode_fork.c
│   ├── xfs_rmap*.c / xfs_refcount*.c
│   ├── xfs_da_btree.c / xfs_da_format.c
│   ├── xfs_sb.c / xfs_ag.c / xfs_log_rlimit.c
│   ├── xfs_dquot_buf.c / xfs_rtbitmap.c / xfs_symlink_remote.c
│   ├── xfs_iext_tree.c / xfs_trans_inode.c / xfs_trans_resv.c
│   ├── xfs_types.c / xfs_bit.c / xfs_defer.c / defer_item.c
│   ├── util.c / logitem.c
│   ├── libxfs_api_defs.h / libxfs_io.h / libxfs_priv.h
│   └── (40 个对应 .h 头文件)
│
├── libxlog/                 ← Vendored libxlog 静态库（2 .c）
│   ├── util.c
│   └── xfs_log_recover.c    ← journal 重放（在 db/init.c 中提供 stub）
│
└── libfrog/                 ← Vendored libfrog 静态库（15 .c + 1 .h）
    ├── crc32defs.h
    ├── crc32.c                ← CRC32 实现
    ├── gen_crc32table.c       ← host 编译运行生成 crc32table.h
    ├── avl64.c / bitmap.c     ← AVL 树 / bitmap
    ├── radix-tree.c / list_sort.c
    ├── ptvar.c / workqueue.c  ← 多线程
    ├── paths.c / topology.c   ← 块设备路径与拓扑
    ├── projects.c / linux.c
    ├── convert.c / fsgeom.c
    └── util.c
```

## 文件统计

| 部分 | 文件数 | LoC |
|---|---:|---:|
| `db/` (xfsrecover) | 17 | ~5,500 |
| `libxfs/` (vendored) | 85 | ~26,000 |
| `libxlog/` | 2 | ~700 |
| `libfrog/` | 16 | ~3,800 |
| `include/` | 32 | ~3,200 |
| `docs/` | 8 | ~1,500 |
| `testfw/` | 6 + cases | ~1,000 |
| 顶层文件 | 6 | ~1,500 |
| **合计** | **172** | **~43,000** |

## 与原 xfsprogs 的关系

仓库**起源**于 xfsprogs 6.10 的 fork。R1+R2+R3 之后只保留：

- 我们自己写的 `db/recover_*.c + init.c`（5,500 LoC，**100% 自有**）
- 被链接的三个 vendored 库 `libxfs / libxlog / libfrog`（~30,000 LoC，**xfsprogs 上游**）
- 共享头文件 `include/`（~3,200 LoC，xfsprogs 上游）

删除的内容：

- 13 个无关工具子目录（`copy/ fsr/ growfs/ io/ logprint/ mkfs/ quota/ repair/ scrub/ ...`）
- 2 个无关库（`libxcmd/ libhandle/`）
- 49 个 db/<topic>.c 交互式命令实现
- autotools 整套（`Makefile / configure.ac / m4/ / libtool`）
- xfsprogs 包装资源（`debian/ doc/ man/ tools/ po/ logs/`）
- 7 个未引用 `include/*.h`（`command.h / handle.h / jdm.h / parent.h / xfs_metadump.h / xqm.h`）
- 3 个 xfs_db wrapper 脚本（`xfs_admin.sh / xfs_metadump.sh / xfs_ncheck.sh`）

**累计净减约 95,000 LoC**（仓库从 ~140K 缩到 ~43K）。

## 编译与运行

```bash
meson setup build
meson compile -C build
# 二进制: build/db/xfsrecover (~2.7 MB)
sudo ./build/db/xfsrecover -q -r -s /dev/sdb1
```

详见 `README.md` 的"使用"和"推荐参数"小节。

## Refactor 进度

| 阶段 | 状态 | 净 LoC | Tag |
|---|:-:|---:|---|
| Baseline (master a96d6c5) | – | – | – |
| Pre-flight (M8.0 测试修复) | ✅ | +54 | – |
| R1.2 (init.c 死代码) | ✅ | -371 | `refactor-R1.2-checkpoint` |
| R1.3 (db/<topic>.c 闭包) | ✅ | -22,964 | `refactor-R1.3-checkpoint` |
| R2 (xfsprogs 工具树) | ✅ | -70,016 | `refactor-R2-checkpoint` |
| R3 (autotools → meson) | ✅ | -2,481 | `refactor-R3-checkpoint` |
| R3+ cleanup | ✅ | -47,562 | `refactor-cleanup-checkpoint` |
| **R4 (testfw 现代化)** | ✅ | +1,830 | `refactor-R4-checkpoint` |
| R5 (manpage / CHANGELOG) | ⬜ | TBD | – |
| R6 (D3 自包含，可选) | ⬜ | TBD | – |

## 待实现项

- **M10 RMAP 一致性校验**（`docs/M10-rmap-consistency.md`）
- **B5 parent pointer**（等 kernel ≥ 6.13 + xfsprogs ≥ 6.13）
- **E2 realtime subvolume**（等 rt 设备硬件）
- **F1/F2 大盘 IO 优化**（Pass 3 当前 ~24 MB/s，可批量 pread 提升 10×）
- **R5 命名 / 文档**：man/xfsrecover.8、CHANGELOG.md
- **R6 D3 自包含**（可选，长期）：完全去 libxfs 化，自行实现 9 个 libxfs API

## 服务器与测试

| 项目 | 值 |
|---|---|
| 主机 | `ubuntu@101.33.207.161` |
| 设备规划 | `vdb1=10G` 单元 / `vdb2=100G` 端到端 / `vdb3=500G` 大盘 / `vdb4=2T` 压力 / `vdb5=7.4T` 终极 |
| 工作目录 | `/mnt/work/xfs_recover` |
| 二进制 | `/mnt/work/xfs_recover/build/db/xfsrecover`（meson 输出） |
| 兼容符号链接 | `/mnt/work/xfs_recover/db/xfsrecover` → `../build/db/xfsrecover` |
| 测试脚本 | `/mnt/work/testfw/cases/M{0..9,11}/tc_*.sh` |
| 全量回归 | `bash /mnt/work/testfw/run_all.sh` |
