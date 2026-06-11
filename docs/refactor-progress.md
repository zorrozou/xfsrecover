# 重构执行进度跟踪

> 关联设计：`docs/refactor-plan.md`
> 启动日期：2026-06-10
> 工作分支：`refactor/r1-deps-analysis`（**所有重构变更只在分支上，master 永远稳定**）
> 启动 baseline commit：`a96d6c5` (G4 unlimited cap + multi-fingerprint audit + 文档完整化)
> 远端：`https://git.woa.com/zorrozou/xfs_recover.git`

## 回退原则

1. **master 永不动**。所有重构变更全部走 `refactor/*` 分支。
2. **每个阶段一个 checkpoint commit**，并打 `refactor-Rx-checkpoint` 标签，便于直接 `git checkout` 回到任意阶段。
3. **每个阶段必须跑完 28+ 用例 PASS** 才允许打 checkpoint，否则 `git reset --hard` 回上一 checkpoint。
4. **任何阶段失败可直接弃分支**：`git checkout master && git branch -D refactor/...`，主线毫发无损。
5. **每阶段稳定后 merge 回 master**（用户确认的合并节奏）。

## 阶段状态

| 阶段 | 状态 | Checkpoint commit | 回归 | 备注 |
|---|---|---|---|---|
| Baseline | ✅ | `a96d6c5` (master) | 28/28（修测试 fixture 后） | 起点 |
| Pre-flight 测试修复 | ✅ | `f427653` | M8.0 -X→-Z | 真 baseline 是 28/28，测试 race 1/3 |
| R1.1 死代码识别 | ✅ | - | - | 静态分析确认 8 个孤岛函数 |
| R1.2 删除死代码 | ✅ | `86d5f22` (refactor-R1.2-checkpoint) | 28/28 PASS | init.c 611→241 行，merged 到 master |
| R1.3 db/<topic>.c 闭包压缩 | ✅ | `5116bc9` (refactor-R1.3-checkpoint) | 28/28 PASS | 删 49+47 文件，binary 4.3MB→2.8MB |
| R1.4 闭包文档化 | ✅ | （在 R1.3 commit 内） | - | docs/db-min-deps.md |
| R2 拆出独立仓库 | ✅ | `8ef41a2` (refactor-R2-checkpoint) | 28/28 PASS | 收窄 Makefile + 删 16 工具子目录，-70K LoC |
| R3 构建系统重写 | 🔄 进行中 | - | 28/28 PASS | meson 替换 autotools，binary 2.83→2.73 MB |
| R4 testfw 现代化 | ⬜ | - | - | 本机优先 + env-var |
| R5 命名/文档 | ⬜ | - | - | manpage / CHANGELOG |
| R6 D3 自包含（可选） | ⬜ | - | - | 删 third_party/ |

## R1.1 / R1.2 死代码闭包确认

`db/init.c` 1-422 行的死代码闭包（main 0 引用 + 外部模块 0 引用）：

| 函数/全局 | 行 | 类型 | 引用情况 |
|---|---|---|---|
| `select_child` | 51-71 | static func | `db/bmap.c` 也有同名 static 定义不冲突；init.c 内 0 引用 |
| `bmap_one_extent` | 73-110 | static func | `db/bmap.c` 也有同名 static 定义不冲突；init.c 内 0 引用 |
| `recover_block_to_file` | 111-170 | static func | 仅 btree_block_travel/inode_extent_tree_travel 内调用 |
| `xfs_get_block` | 172-200 | static func | 仅 btree_block_travel/inode_extent_tree_travel 内调用 |
| `is_inode_used` | 203-211 | static func | 仅 disk_traverse 内调用 |
| `btree_block_travel` | 213-278 | static func | 仅 inode_extent_tree_travel 内调用 |
| `inode_extent_tree_travel` | 280-365 | static func | 仅 disk_traverse 内调用 |
| `disk_traverse` | 367-421 | static func | 0 引用（顶层死叶节点） |
| `cmdline` / `ncmdline` | 28-29 | static globals | 0 引用 |
| `recover_fd` / `device_fd` | 31 | static globals | 0 引用（init.c 内）。注：`device_fd` 字段在 `recover.h` 的 `recovery_context_t` 里有同名 member，是另一回事 |
| `dinode` | 41 | global | 0 引用（不被 main 也不被 extern 任何外部模块） |
| `offset` | 43 | global | 0 引用（被 main / extern） |
| `st_extent_t` | 44-49 | typedef | 0 引用 |
| `sbp` | 42 | global | 仅 main 内部使用（13 处）。已转为 main 内 local |

变化：init.c 611 行 → 241 行（-371 行 / -383 删 / +14 增）。

## 回退命令速查

```bash
# 完全弃用本次重构（终极回退）
git checkout master
git branch -D refactor/r1-deps-analysis

# 回到上一阶段 checkpoint
git reset --hard refactor-Rx-checkpoint

# 跑回归（确认任何节点是否健康）
ssh ubuntu@101.33.207.161 'cd /mnt/work && bash testfw/run_all.sh'
```

## 每个阶段强制清单

进入下一阶段前必须满足：

- [ ] git status 干净（无 uncommitted change）
- [ ] 编译通过（`make` 无 error / warning 不增多）
- [ ] 跑完整 run_all.sh，**回归数 ≥ baseline 28/28**
- [ ] 当前阶段 commit + 打 tag `refactor-R{x}-checkpoint`
- [ ] 本文 progress 表格状态从 🔄 → ✅
- [ ] 每阶段 merge 回 master（用户决策）
