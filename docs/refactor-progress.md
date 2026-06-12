# 重构执行进度跟踪

> 关联设计：`docs/refactor-plan.md`
> 项目结构：`docs/PROJECT_STRUCTURE.md`
> 启动日期：2026-06-10
> 工作分支策略：refactor/* 分支 → 验证 → fast-forward 到 master → push
> 远端：`https://git.woa.com/zorrozou/xfs_recover.git`

## 回退原则

1. **master 永远稳定**：每次合并前都跑 28+ 用例回归确认零回归
2. **每阶段独立 checkpoint**：commit + tag `refactor-Rx-checkpoint`，可单独回退
3. **失败立即弃分支**：`git checkout master && git reset --hard refactor-R{x-1}-checkpoint`
4. **用户决策节奏**：每阶段稳定后 merge 回 master 并 push

## 阶段总进度

| 阶段 | 状态 | LoC 净变 | Checkpoint commit + Tag | 备注 |
|---|:-:|---:|---|---|
| Baseline | ✅ | 0 | `a96d6c5` (master) | 起点 |
| Pre-flight 测试修复 | ✅ | +54 | `f427653` | M8.0 测试用 -X 做"未知选项"，G4 后冲突，改 -Z |
| **R1.1** 死代码识别 | ✅ | – | （静态分析，无 commit） | nm 实证 init.c 8 个孤岛函数 |
| **R1.2** 删除死代码 | ✅ | -371 | `86d5f22` ★ `refactor-R1.2-checkpoint` | init.c 611→241 行 |
| **R1.3** db/<topic>.c 闭包压缩 | ✅ | -22,964 | `5116bc9` ★ `refactor-R1.3-checkpoint` | 删 49+47 文件，binary 4.3 MB → 2.8 MB |
| **R1.4** 闭包文档化 | ✅ | +128 | （在 R1.3 commit 内） | docs/db-min-deps.md |
| **R2** 拆出独立项目 | ✅ | -70,016 | `8ef41a2` ★ `refactor-R2-checkpoint` | 删 16 个无关工具子目录 |
| **R3** Meson 替换 autotools | ✅ | -2,481 | `98f5cbd` ★ `refactor-R3-checkpoint` | 6 秒 ninja，binary 2.83→2.73 MB |
| **R3+ cleanup** | ✅ | -47,562 | `c684b2f` ★ `refactor-cleanup-checkpoint` | 删 debian/doc/man/po/tools/logs + 7 unused include + 3 db scripts |
| **R4** testfw 现代化 | ✅ | +1,830 | `7fec219` ★ `refactor-R4-checkpoint` | env-var 驱动 / 28 cases 入 git / local-run.sh loopback |
| **R5** manpage / CHANGELOG | ⬜ | TBD | – | man/xfsrecover.8 + CHANGELOG.md |
| **R6** D3 自包含（可选） | ⬜ | TBD | – | 删 third_party/，自行实现 9 个 libxfs API |

**累计已减约 141,500 LoC（从 ~140K 缩到 ~43K，含 R4 新增的 +1,830 测试代码）**。

## 当前阶段（2026-06-12）

R1+R2+R3+cleanup+R4 全部完成、master 推送至 git.woa.com，最近一次回归 28/28 PASS（`run_all_summary_20260612_102423.md`）。

剩下 R5（manpage / CHANGELOG，半天工作量）和 R6（D3 自包含，3-5 天可选）。仓库已经是一个**可独立运行、独立测试、独立编译**的完整工程：

- 顶层 8 个目录 + 4 个文件（README/PLAN/TEST_RESULTS/meson.build）
- 单二进制：`build/db/xfsrecover` (2.73 MB)
- 测试入口：`testfw/run_all.sh`（生产服）+ `testfw/local-run.sh`（任意 Linux 主机）
- 完整文档：用户面向 + 设计 + 重构进度 + 闭包分析方法

## 各阶段细节回顾

### R1.1 + R1.2 — init.c 死代码清理

通过 `nm -u` 编译产物分析（金标准），确认 init.c 1-422 行的 **8 个函数 + 6 个全局 + 1 个 typedef** 全部为孤岛死代码：

| 类型 | 名称 | 状态 |
|---|---|---|
| static func | `select_child` | 与 db/bmap.c 同名 static，init.c 内 0 引用 |
| static func | `bmap_one_extent` | 与 db/bmap.c 同名 static |
| static func | `recover_block_to_file` | 仅 btree_block_travel/inode_extent_tree_travel 内调用 |
| static func | `xfs_get_block` | 同上 |
| static func | `is_inode_used` | 仅 disk_traverse 内调用 |
| static func | `btree_block_travel` | 仅 inode_extent_tree_travel 内调用 |
| static func | `inode_extent_tree_travel` | 仅 disk_traverse 内调用 |
| static func | `disk_traverse` | 顶层死叶节点（0 引用） |
| globals | cmdline / ncmdline / recover_fd / device_fd / dinode / offset | 0 引用 |
| typedef | `st_extent_t` | 0 引用 |
| global | `sbp` | 仅 main 用，已转为 main 内 local |

**验证**：编译 clean / 28+1 PASS / binary 大小不变。

### R1.3 — db/<topic>.c 闭包压缩

`nm -u init.o recover_*.o` 显示我们的代码引用 49 个 db/<topic>.c 文件中**仅 2 个符号**：`type_set_tab_crc/spcrc`（仅切换 `typtab`，但 `typtab` 仅被原 xfs_db 命令读，xfsrecover 不进命令循环）。

→ 删除这 2 个调用，**整个闭包 = 0**。`libxlog` 唯一外部依赖 `xlog_recover_do_trans` 用 3 行 stub 内联到 init.c。

**变化**：CFILES 63→14，HFILES 50→2，删除 49+47 = 96 文件 / -22,964 LoC。

### R2 — 拆出独立项目

顶层 `Makefile` 收窄：
- `DLIB_SUBDIRS`: `libxlog libxcmd libhandle` → `libxlog`
- `TOOL_SUBDIRS`: 14 个 → `db`（`po` 条件保留）

物理删除 16 个目录：13 个工具（copy / fsr / growfs / io / logprint / mkfs / quota / repair / scrub / spaceman / mdrestore / rtcp / fsck / estimate）+ 2 个不再链接的库（libxcmd / libhandle）+ 已合并的旧工具 fsck/rtcp。

**变化**：204 文件 / -70,016 LoC。

### R3 — Meson 替换 autotools

新建 `meson.build` 和 `db/meson.build`，删除整套 autotools 文件（`Makefile / configure.ac / m4/ / include/buildmacros / include/buildrules / include/install-sh / 各子目录 Makefile`）。

关键设计：
- 平台探测在 meson 里做（`cc.has_function`、`cc.sizeof`、`dependency()`）
- `platform_defs.h` 通过 sed pipeline 处理 autoconf 模板（`#undef FOO` 替换为 `#define FOO value`）
- `gen_crc32table` 用 `native: true` host 二进制 + `custom_target` 生成 `crc32table.h`
- `libxfs` 单独加 `-DNDEBUG`（绕开 stale ASSERT 引用），其他 `-DDEBUG`

**变化**：35 文件 / -2,481 LoC。`make` → `meson setup build && meson compile -C build`。Build 时间从 ~30s 降到 ~6s。

### R3+ Cleanup（本次提交）

继续清理 R1-R3 没碰到的 xfsprogs 残留：
- `debian/`（xfsprogs deb 包脚本）
- `doc/`（xfsprogs 文档：CHANGES / CREDITS / INSTALL / sparse.txt / README-env-vars.txt）
- `man/`（xfsprogs 各工具 manpage：xfs_db / xfs_repair / mkfs.xfs / ... 共 24 个）
- `tools/`（libxfs-apply / libxfs-diff / find-api-violations.sh / xfsbuflock.py — xfsprogs 维护工具）
- `logs/`（历史调试日志）
- `po/`（xfsprogs 德/波兰语翻译，与 xfsrecover 字符串无关）
- 7 个 unused `include/*.h`（command / handle / jdm / parent / xfs_metadump / xqm；`linux.h` 经 `<xfs/linux.h>` 引用，保留）
- 3 个 db wrapper 脚本（xfs_admin.sh / xfs_metadump.sh / xfs_ncheck.sh）
- `VERSION`（autotools 包版本号文件，meson 已在 meson.build 里写）
- `db/M5_JOURNAL_BUG_TODO.md` 移到 `docs/`

**变化**：~140 文件 / ~-48,000 LoC。

### R4 testfw 现代化

把测试框架从"硬绑生产测试服"改造为"任意主机即跑"：

- **R4.1 sync 28 cases 入 git**：从 `/mnt/work/testfw/cases/M{0..9}/` 拉所有用例到 `testfw/cases/`，包括框架文件 `lib/common.sh / lib_xfs_test.sh / run_all.sh`。删除 `testfw/` 顶层 5 个早期 ad-hoc 脚本（tc_c1_combined / tc1_small / tc2_medium / tc3_dir / tc3_large / tc67_carve_attr）。
- **R4.2 env-var 化**：lib_xfs_test.sh / lib/common.sh / run_all.sh 全部改成 `${VAR:-default}` 形式：
  - `WORK` / `LOG_DIR` / `MANIFEST_DIR` / `RECOVER_BASE` / `TARGET_MNT`
  - `TOOL`（默认 `${WORK}/xfs_recover/build/db/xfsrecover`）
  - `DEV_TINY` / `DEV_MID` / `DEV_BIG` / `DEV_HUGE` / `DEV_TB`
  - `ALLOWED_DEVS`（白名单也可被覆盖，loopback 测试时塞自己的设备）
  - `TESTFW_DIR`（自动从 `BASH_SOURCE` 推断）
  
  所有用例的 `. /mnt/work/testfw/lib/common.sh` 改为 `. "${TESTFW_DIR:-/mnt/work/testfw}/lib/common.sh"`。
  
  M3.1 / M4.3 注入脚本里 hardcode 的 `/dev/vdb1` 改为 `$DEV_TINY`，Python heredoc 通过 `os.environ["DEV_TINY"]` 拿。
  
  M11 用例：`DEV=${DEV_TINY:-/dev/vdb1}` / `DEV=${DEV_BIG:-/dev/vdb3}`，sanity-guard 同时接受 `/dev/vdb[1-5]` 和 `/dev/loopN`。

- **R4.3 写 testfw/local-run.sh**：本机回环跑回归驱动器
  - 用 `truncate` + `losetup` 创建 sparse 文件 + loop device（默认 256 MB）
  - 设置完 env-var 后 `bash run_all.sh M0` 跑小盘 milestone
  - `trap EXIT` 自动清理 loop / mount / tmp
  - macOS / WSL1 不支持，Linux 才能跑

- **R4.4 服务器回归 + commit + push**：用例对默认值（vdb1..5）跑出来必须 28/28 PASS。

### R5 manpage / CHANGELOG（待办）

- `man/xfsrecover.8`（标准 manpage）
- `CHANGELOG.md`（从 commit 历史整理 9 个 milestone + 重构）
- 把 README 里的"基于 xfsprogs xfs_db 改造"改为"独立项目，依赖 vendored libxfs/libxlog/libfrog"

### R6 D3 自包含（可选，长期）

把对 libxfs 的 9 个 API 依赖收敛到 `xfs_compat/`（自己写），最终删除 third_party。预计 3-5 天。

## 回退命令速查

```bash
# 完全弃用本次清理
git reset --hard refactor-R3-checkpoint

# 回到 R2（删除 meson，回到 autotools 状态）
git reset --hard refactor-R2-checkpoint

# 回到 R1.3（删除前的 xfsprogs 工具树）
git reset --hard refactor-R1.3-checkpoint

# 终极：回 baseline
git reset --hard a96d6c5
```

## 服务器同步流程

每次本地改完之后：

```bash
# 1) sync source
rsync -avz --exclude=.git --exclude=build ./ ubuntu@101.33.207.161:/mnt/work/xfs_recover/

# 2) clean meson build on server
ssh ubuntu@101.33.207.161 'cd /mnt/work/xfs_recover && rm -rf build && meson setup build && meson compile -C build'

# 3) ensure compat symlink for testfw
ssh ubuntu@101.33.207.161 'ln -sf ../build/db/xfsrecover /mnt/work/xfs_recover/db/xfsrecover'

# 4) run regression
ssh ubuntu@101.33.207.161 'bash /mnt/work/testfw/run_all.sh'
```
