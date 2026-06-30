# 项目结构

仓库起源是 xfsprogs 6.10 的 fork，经重构（refactor R1–R6，见 `development.md`）抽成只保留恢复工具 + 必需 vendored 库的独立工程。

## 目录树

```
xfs_recover/
├── README.md                用户面向：功能 / 构建 / 使用
├── meson.build              Meson 顶层构建（R3 替换 autotools）
├── .gitignore
├── LICENSES/                GPL-2.0 / LGPL-2.1
│
├── db/                      xfsrecover 核心代码（产品，100% 自有）
│   ├── meson.build          二进制构建规则
│   ├── init.c               main + libxfs 引导 + CLI 解析
│   ├── recover.h            公共类型 / recovery_context_t / flags
│   ├── recover_scan.c       Pass 1–8 总调度 + checkpoint
│   ├── recover_inode.c      C1 inode 恢复
│   ├── recover_bmbt.c       C2 BMBT 块恢复
│   ├── recover_dir.c        C3 目录恢复
│   ├── recover_journal.c    C4 journal 恢复 + M11 replay
│   ├── recover_rmap.c       C5 rmapbt 反向映射
│   ├── recover_carve.c      C6 文件签名雕刻
│   ├── recover_attr.c       C7 扩展属性 + symlink
│   ├── recover_refcount.c   reflink / refcount (M7)
│   ├── recover_repair.c     G1 RMAP→BMBT 重建 (M9)
│   ├── recover_correlate.c  合并 / 去重 / 输出 / path-tree 合成
│   ├── recover_physscan.c   G2 全盘 dinode magic 扫描
│   ├── recover_segscan.c    G4 连续非零段聚合
│   └── recover_pathutil.c / recover_util.{c,h}
│
├── docs/                    文档（见下"文档地图"）
├── testfw/                  测试框架（28 milestone 用例 + M11 + Mall + 改进轮注入用例）
│   ├── run_all.sh / local-run.sh / lib_xfs_test.sh / lib/common.sh
│   ├── cases/{M0..M9, M11, Mall}/
│   └── recovery_matrix/     场景召回率矩阵（gen_corpus / run_matrix / audit）
├── test/                    meson 单测（3 个：recover_util / pathutil / btree_addr）
│
├── include/                 vendored 共享头（platform_defs.h.in / xfs*.h / libxfs.h …）
├── libxfs/                  vendored libxfs 静态库（45 .c + 40 .h）
├── libxlog/                 vendored libxlog 静态库（2 .c）
└── libfrog/                 vendored libfrog 静态库（15 .c + 1 .h）
```

## 代码量

| 部分 | 文件 | LoC | 归属 |
|---|---:|---:|---|
| `db/`（产品） | 20 | 7,553 | **100% 自有** |
| `libxfs/`（vendored） | 85 | 64,440 | xfsprogs 上游 |
| `libfrog/`（vendored） | 16 | 5,159 | xfsprogs 上游 |
| `libxlog/`（vendored） | 2 | 1,842 | xfsprogs 上游 |
| `include/` | 36 | 3,827 | xfsprogs 上游 |
| **C/H 合计** | **159** | **~83,000** | |

> 产品代码仅 `db/` 的 ~7.5K LoC；其余 ~75K 是 vendored 的 libxfs/libfrog/libxlog（只读磁盘结构定义 + 9 个实际使用的 libxfs API 的实现链）。早期文档的"~43K"数字是旧统计口径（低估了 vendored libxfs），实际跟踪的 C/H 约 83K。

重构累计净减约 **141,500 LoC**（fork 初 ~140K → 现 ~83K 含 vendored，其中产品仅 7.5K）—— 删除了 13 个无关工具子目录、2 个无关库、49 个 db/ 交互命令实现、整套 autotools、xfsprogs 包装资源。

## 文档地图

| 文档 | 内容 |
|---|---|
| `README.md` | 功能 / 构建 / 使用 / 输出结构 / 快速测试 |
| `docs/architecture.md` | 8 遍扫描架构 / 7 通道 / 元数据归属 / XFS 结构参考 |
| `docs/development.md` | 开发历程（里程碑 / 重构 / 改进轮） |
| `docs/testing.md` | 测试方法与运行 |
| `docs/recovery-results.md` | 召回率结果汇总 |
| `docs/roadmap.md` | 已知限制与待办 |
| `docs/project-structure.md` | 本文 |
| `docs/g2-g3-g4-physscan.md` | G2/G4 物理兜底专题（已实现） |
| `docs/m11-journal-replay.md` | M11 journal replay 专题（已实现） |
| `docs/internal.md` | 服务器 / 设备 / 仓库等内部信息（团队内部） |
| `docs/archive/` | 被取代的历史文档（原样保留备查） |

## 编译与运行

```bash
meson setup build
meson compile -C build
# 二进制: build/db/xfsrecover (~2.7 MB)
sudo ./build/db/xfsrecover -q -r -s /dev/sdb1
```

详见 `README.md`。
