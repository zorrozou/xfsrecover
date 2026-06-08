# 重构计划：xfsrecover 抽离为独立项目

> **状态**: 📌 待实现
> **优先级**: 中（不阻塞当前功能，但代码长期演进的必要工作）
> **工时估算**: 5-7 个工作日（最小可交付）；带 D3 自包含 +3-5 天
> **触发条件**: 等大盘验证（vdb3 500G / vdb4 2T）有完整 baseline 数据后启动
> **创建日期**: 2026-06-08

## 背景

当前仓库是 xfsprogs 6.x.x 的 fork，xfsrecover 作为 `db/` 子目录里的一个工具存在。这种结构有两个问题：

1. **代码冗余巨大**：仓库 ~30M+，绝大部分（repair/scrub/io/mkfs/quota/fsr 等十几个子目录）跟 xfsrecover 完全无关，但 `make` 默认会全编。
2. **演进受限**：xfsrecover 的 5.2K LoC 散在 xfsprogs 50+ 个 db/ 模块中间，修改和测试都要拉一整个 xfsprogs 工具链。升级 xfsprogs 时还要跟一堆无关代码冲突。

## 摸底事实

- `db/recover_*.c` (11 文件 / 5234 LoC)：**100% 我们的代码**
- `db/init.c` (604 行)：main 是我们的；前 422 行是历史死代码（`select_child` / `bmap_one_extent` / `recover_block_to_file` / `btree_block_travel` / `inode_extent_tree_travel` / `disk_traverse`），编译时仅 `-Wunused-function` warning
- `db/<topic>.c` (49 文件 / ~33K LoC)：xfsprogs 原代码，**唯一硬依赖**是 `init.c` 调用了 `type_set_tab_crc/spcrc`（但 xfsrecover 后续 recover_*.c 不依赖它的产物）
- 真正用到的 `libxfs_*` API 仅 9 个：
  - `libxfs_init / libxfs_buftarg_init / libxfs_mount / libxfs_sb_from_disk`
  - `libxfs_readbufr / libxfs_putbuf / libxfs_purgebuf`
  - `libxfs_bmbt_disk_get_all` · `xfs_inobt_btrec_to_irec` · `xfs_bmbt_maxrecs`
  - `xfs_sb_version_haslazysbcount`
- 大量 struct 定义来自 `libxfs/xfs_format.h`、`libxfs/xfs_da_format.h`、`libxfs/xfs_log_format.h`——这些是**只读的磁盘结构定义**

## 三种独立方案

### 方案 D1：依赖系统 libxfs

```
xfsrecover  →  apt install libxfs-dev → 链接系统 -lxfs -lhandle
```

| 优 | 劣 |
|---|---|
| 仓库最小（只剩 src/ ~6K LoC） | xfs/-dev 包随发行版变化 |
| 跟随系统 xfsprogs 升级 | Ubuntu 24.04 是 xfsprogs 6.6（不支持 parent ptr） |
| 标准做法 | `pkg-config` 不一定有，要手动找 .pc |
| 升级后免费拿到新特性 | API 变更可能破坏 |

### 方案 D2：vendor xfsprogs 子集（推荐第一阶段）

```
xfsrecover/
├── src/                    ← 我们的代码
└── third_party/xfsprogs/   ← 完整 xfsprogs git submodule，固定版本
    ├── libxfs/  libxlog/  libfrog/  libxcmd/  include/
    └── (其余 tool 目录全删)
```

| 优 | 劣 |
|---|---|
| 编译可控（固定版本，不靠系统） | 仓库 ~3M（仍比当前小 10×） |
| 同代码在不同发行版编译一致 | 升级 xfsprogs 要 git submodule update |
| 当 OS xfsprogs 太老时仍可拿新版 |  |

### 方案 D3：完全去 libxfs 化（自包含）

把我们用到的 9 个 libxfs API + 必要的 struct 定义抽出来，写本地最小 libxfs：

```
xfsrecover/src/
├── main.c
├── recover_*.c
└── xfs_compat/             ← 我们自己写的最小 libxfs 替代
    ├── xfs_types.h         (从 libxfs/xfs_format.h 抽)
    ├── xfs_da_format.h
    ├── xfs_log_format.h
    ├── xfs_arch.h          (be32_to_cpu 等)
    ├── buf_io.c            (libxfs_readbufr 等价：直接 pread)
    ├── inobt.c             (xfs_inobt_btrec_to_irec)
    └── bmbt.c              (libxfs_bmbt_disk_get_all)
```

| 优 | 劣 |
|---|---|
| **零外部依赖** | 工作量最大（~2000 LoC 移植 + 测试） |
| 单文件 build | 失去 libxfs 后续修复 |
| 跨发行版完全一致 | XFS 格式演进要手动跟 |
| 容易做 cross-compile | 风险高（容易抄错位移） |

## 推荐路线：D2 → 渐进 D3

**第一阶段 D2**（稳定主线）：把 xfsprogs 作为 third_party submodule，**只保留 libxfs/libxlog/libfrog/libxcmd/include**，删 db/ 之外的所有 tool 目录。

**第二阶段（可选 D3）**：M11/M12 阶段把对 libxfs 的依赖收敛到 `xfs_compat/`，最终把 third_party 也删掉。

**不建议直接做 D1**：xfs/-dev 包跨发行版差异大，CI 上会麻烦。

## 目标项目结构

```
xfsrecover/                ← 干净独立项目
├── meson.build 或 CMakeLists.txt   ← 现代构建系统
├── README.md / PLAN.md / TEST_RESULTS.md
├── CHANGELOG.md
├── LICENSE / AUTHORS
├── .gitignore  .clang-format  .editorconfig
├── src/
│   ├── main.c               ← 从 init.c 抽出 main + libxfs 引导
│   ├── recover.h
│   ├── recover_scan.c       ← 6-pass 调度
│   ├── recover_inode.c
│   ├── recover_bmbt.c
│   ├── recover_dir.c
│   ├── recover_rmap.c
│   ├── recover_refcount.c
│   ├── recover_journal.c
│   ├── recover_carve.c
│   ├── recover_attr.c
│   ├── recover_repair.c
│   └── recover_correlate.c
├── include/
│   └── xfsrecover/         ← 公共类型，方便分头文件
│       ├── recover.h       (recovery_context_t, channel enum)
│       ├── extent.h
│       ├── manifest.h
│       └── progress.h
├── tests/
│   ├── lib/common.sh       ← 从 testfw/lib/ 来
│   ├── run_all.sh
│   ├── M0/ ... M9/         ← 28 个用例
│   └── README.md
├── docs/
│   ├── architecture.md
│   ├── recovery-strategy.md
│   ├── refactor-plan.md    ← 本文（归档）
│   └── milestones/         ← M0_DONE.md ... M9_DONE.md 归档
├── man/
│   └── xfsrecover.8        ← 标准 manpage
└── third_party/
    └── xfsprogs/           ← git submodule (D2 阶段)；D3 后删除
```

## 详细实施计划（基于 D2 → 渐进 D3）

### 阶段 R1：验证 db/ 主体可剥离（探索性，0 风险）

> **目标**：搞清楚到底能不能从 `xfsrecover` 里删 db/<topic>.c 49 个文件。

| 步骤 | 内容 | 验证 |
|---|---|---|
| R1.1 | 在测试机克隆 master 到 worktree。改 db/Makefile 的 CFILES，**只留** recover_*.c + init.c + 必须的最小集（`type.c command.c output.c sig.c…`）一个个减 | `make` 通过 |
| R1.2 | 删 init.c 1-422 行的死代码（`select_child`、`bmap_one_extent`、`btree_block_travel` 等），保留 main + 静态变量 | run_all 28/28 |
| R1.3 | 减到不能再减 → 这就是"真实代码依赖闭包" | 出现编译/链接错才停 |
| R1.4 | 文档：把闭包列表写下来（哪些 db/ 模块是 xfsrecover 真正必需的） | `docs/db-min-deps.md` |

**预期产出**：
- `init.c` 从 604 行降到 ~180 行
- db/<topic>.c 从 49 个降到 ~5 个（推测：command/output/type 加几个支撑文件）
- 或者发现**完全可以删 0 个**（即只靠 libxfs 就够），那直接进 R2

**预期工时**：1-2 天

### 阶段 R2：拆出独立仓库

| 步骤 | 内容 |
|---|---|
| R2.1 | 新建 git 仓库 `xfsrecover.git`（git.woa.com 上） |
| R2.2 | 用 `git filter-repo` 从 xfs_recover.git 提取 `db/recover_*.c db/init.c db/recover.h db/M5_*.md` 的完整 commit 历史 |
| R2.3 | 移到 `src/` 目录（保留 9 个 milestone commits 的 sha） |
| R2.4 | testfw/cases/ 移到 `tests/` 目录 |
| R2.5 | 文档（README / PLAN / TEST_RESULTS）调整路径引用 |
| R2.6 | 把 R1 验证过的 db/<topic>.c 闭包（如果有）移进 `src/xfs_compat/` 或当作辅助文件 |

**预期工时**：半天

### 阶段 R3：构建系统重写

| 步骤 | 内容 |
|---|---|
| R3.1 | 选 Meson（推荐）或 CMake 替换 autotools — autotools 是为 xfsprogs 整体设计的，对单工具太重 |
| R3.2 | xfsprogs 加为 git submodule 在 `third_party/xfsprogs/`，固定到特定 tag (v6.10.0 测过的) |
| R3.3 | meson.build 编译 third_party/xfsprogs/libxfs/libxlog/libfrog 为静态库 |
| R3.4 | src/*.c 链接静态库 → 二进制 `xfsrecover` |
| R3.5 | `meson test` 包装 tests/run_all.sh |

**预期工时**：1-2 天

### 阶段 R4：testfw 现代化

| 步骤 | 内容 |
|---|---|
| R4.1 | tests/cases/ → 28 个用例不变 |
| R4.2 | 加 `tests/conftest.sh` 替代 `testfw/lib/common.sh` |
| R4.3 | run_all.sh 加 `--device <dev>` 参数（不再硬写 vdb1） |
| R4.4 | 所有 `sshpass -p '...'` 那种远程跑改成 **本机优先**：tests/local-run.sh |
| R4.5 | （可选）GitLab CI / GitHub Actions：在 ubuntu-22.04 / 24.04 容器跑 tests |

**预期工时**：1-2 天

### 阶段 R5：去除最后的 xfsprogs 命名痕迹

| 步骤 | 内容 |
|---|---|
| R5.1 | 改包名：`PACKAGE=xfsrecover`、`VERSION=1.0.0`、`PROGNAME=xfsrecover` |
| R5.2 | 写 `man/xfsrecover.8`（从 README CLI 节生成） |
| R5.3 | 写 `CHANGELOG.md`（从 9 个 commit message 整理） |
| R5.4 | 加 `LICENSE`（GPL-2.0，跟 xfsprogs 一致）+ `AUTHORS` |
| R5.5 | 加 `.clang-format` `.editorconfig` `.gitignore` |
| R5.6 | 删 PR.md / 内部测试日志类（如果重构前没删干净） |

**预期工时**：半天

### 阶段 R6（可选，长期）：D3 自包含

| 步骤 | 内容 |
|---|---|
| R6.1 | 写 `src/xfs_compat/{types,arch,format,log_format,da_format}.h`，从 third_party 拷贝必要的 struct/宏 |
| R6.2 | 实现最小的 9 个 libxfs API 替代（buf_io.c, inobt.c, bmbt.c） |
| R6.3 | 切换 src/recover_*.c 的 include 从 `<libxfs.h>` → `<xfsrecover/xfs_compat.h>` |
| R6.4 | 跑 28 测试用例验证零回归 |
| R6.5 | 删 third_party/xfsprogs/ |

**预期工时**：3-5 天

## 总览

| 阶段 | 时长 | 风险 | 必做？ |
|---|---|---|---|
| R1 探索剥离 | 1-2 d | 低 | ★ 必做（验证可行性） |
| R2 提取仓库 | 0.5 d | 低 | ★ 必做 |
| R3 构建系统 | 1-2 d | 中（meson 学习） | ★ 必做 |
| R4 testfw 现代化 | 1-2 d | 低 | ★ 必做 |
| R5 命名/文档 | 0.5 d | 低 | ★ 必做 |
| R6 自包含 D3 | 3-5 d | 高 | 可选，长期目标 |

**最小可交付**：R1+R2+R3+R4+R5 = **5-7 个工作日**
**带 D3 自包含**：再 +3-5 天 = **8-12 个工作日**

## 关键风险

1. **R1 的真实闭包可能比预期大**：如果 `command.c / output.c / type.c` 等也被 init.c 间接引用，闭包就不止 5 个文件。R1 要诚实把闭包做大。
2. **libxfs 版本兼容**：选定的 xfsprogs tag 必须支持服务器 kernel 6.8（v6.10.0 测过）。
3. **测试机器依赖**：tests/cases/ 当前直接读 `/mnt/work/...` 路径硬编码。R4 要全部改成 env var 可配置。
4. **大盘测试稳定性优先**：R 系列必须**等大盘验证有结果再开始**。否则改坏的话没法判断是不是新 bug。

## 启动条件

启动本计划前，应确认以下条件全部满足：

- [ ] vdb3 500G 大盘综合测试已完成，召回率 / 通道命中数已记录到 TEST_RESULTS.md
- [ ] master 分支处于稳定状态（28/28 PASS, 0 regression）
- [ ] 已与项目所有者讨论是否走 D2 还是 D3
- [ ] 决定新仓库托管位置（git.woa.com / 内部 GitLab / GitHub）
- [ ] 决定构建系统（Meson 还是 CMake）

## 参考

- 当前实现：commit `8704b98` (M9) + `807659b` (docs)
- xfsprogs 上游：https://git.kernel.org/pub/scm/fs/xfs/xfsprogs-dev.git
- 选定版本：v6.10.0（已验证可编译，与 kernel 6.8 兼容）
