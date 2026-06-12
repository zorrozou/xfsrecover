# xfsrecover — XFS 数据恢复工具

恢复 XFS 文件系统上误删除或元数据损坏的文件。新增 7 个恢复通道 + 8 遍扫描架构。

## 现状

- **9 个里程碑全部完成**（M0–M9）
- **M11 已落地**：journal-aware inode field replay
- **G2/G4 已落地**：全盘 dinode 扫描 + 连续非 0 段聚合（兜底物理恢复）
- **重构 R1-R4 完成**：从 xfsprogs fork 抽出独立项目，autotools → meson，testfw 现代化（env-var 驱动 / 28 cases 入 git / 本机 loopback）；仓库 ~140K LoC → ~43K LoC
- run_all 回归 **28/28 PASS, 0 regression**（M0-M9 + M11）
- vdb3 500GB clean-rm 实测：**75% sha256 一致 + 8% PARTIAL** = 83% any-hit recall

## 核心特性

### 五种 sha256 一致的恢复路径

| 路径 | 适用场景 | 实现里程碑 | 端到端用例 |
|---|---|---|---|
| Pass 2 inobt | 干净 unmount 但 inode 未清空（罕见） | M1 | tc_M10_freed |
| Pass 5 journal DEXT | fsync 过的文件 + journal 未绕圈覆盖 | M5 ★ | tc_M51_journal_dext |
| Pass 5 journal replay | 盘上 inode 字段 stale（journal LSN 更新） | **M11** ★ | tc_M11_journal_replay |
| Pass 6 RMAP→BMBT | inode 物理损坏 / journal 已覆盖 | M9 ★ | tc_M90_rmap_rebuild |
| **Pass 7/8 物理扫描兜底** | **clean rm + clean umount（XFS 设计天花板）** | **G2 + G4** ★★ | **tc_G4_v3** |

五条路径相互兜底——只要 **inode 字段 / journal commit / RMAP / 物理 byte 残留** 至少一个完整，删除/损坏的文件就有机会恢复。

#### G2/G4 兜底成果（vdb3 500G clean-rm 实测）

| 文件类型 | 召回率 |
|---|:---:|
| 4 KB - 4 GB dense 文件 | **100%** sha256 一致 ✅ |
| 512 MB × 4 fragmented 文件 | **100%** sha256 一致 ✅ |
| sparse 文件（1G/10G holes） | PARTIAL（数据 chunks 都捞出，无法重组）|
| ≤ 1KB 子块小文件 | 0%（XFS 物理极限 — 4K 块容纳多文件无法分隔）|

### 7 个恢复通道

| 通道 | 类型 | 说明 |
|---|---|---|
| C1 | inode 恢复 | inobt 遍历，5 级删除置信度，extent map 提取 + LOCAL fork 解码（含 sf-dir / sf-symlink） |
| C2 | BMBT 块恢复 | 孤儿 BMBT 块识别 + bb_owner 反向归属到原 inode |
| C3 | 目录恢复 | data block + LEAF/LEAFN/NODE/FREE 全 magic 识别 + dir3.owner 提取 |
| C4 | journal 恢复 | iclog 循环数据还原（B4） + DEXT/DBROOT/DDATA 解码 + C1 流程注入 |
| C5 | RMAP 反向映射 | 全 AG rmapbt walk + INODE 孤儿 dispatch + 重建 BMBT |
| C6 | 文件签名雕刻 | 13 种签名 + PDF/ZIP/SQLite 多块跟踪（终止符或 header 解码） |
| C7 | 扩展属性 | symlink 目标 + V4/V5 attr leaf + remote xattr + da3_blkinfo.owner 归属 |

### 8 遍扫描架构（M0-M9 + G2/G4 兜底）

```
Pass 1: AG headers (AGF + AGI + AGFL 含元数据释放区扫描)
Pass 2: inobt walk → C1 inode 恢复 + sparse holemask 处理
Pass 3: BNO 自由空间扫描 → magic dispatch 到 C2/C3/C6/C7
Pass 4: rmapbt walk → C5 + 孤儿 BMBT/INODE owner dispatch
Pass 4.5: refcountbt walk → reflink 共享段 + CoW staging dump (D2/E3)
Pass 5: journal scan → cycle data 还原 + CIL 状态机解码 → 注入 C1
        + M11 journal-aware inode replay (LSN > on-disk → override)
Pass 6: RMAP→BMBT extent reconstruction → 兜底拯救物理损坏 inode (G1)
Pass 7: 全盘 dinode magic 扫描 → 捞 inobt-forgotten + journal-buffer 残留 (G2)
Pass 8: 全盘连续非 0 段聚合 → photorec 风格兜底，无签名约束 (G4)
```

### 元数据归属

每个恢复出来的文件在 manifest 中带 `ino` 字段：
- C1 / C4 直接读 inode 自身的 di_ino
- C2 BMBT 块从 `bb_u.l.bb_owner` 取
- C3 dir3 块从 `xfs_dir3_data_hdr.hdr.owner` 取
- C7 attr3 leaf 从 `xfs_da3_blkinfo.owner` 取
- C5 RMAP 从 `rm_owner` 字段取
- 通过 dir_entries[] + parent_ino 链合成 `tree/<path>/<file>` 软链结构

### reflink / refcount 感知 (M7)

- 识别 refcountbt 中 refcount > 1 的共享段
- CoW staging 段（rc_startblock 高位标志）单独 dump 到 `cow_blocks/`
- 跨通道 (C1/C2/C6) `claimed[]` 区间集去重，防止同一物理段输出多份

## 输出结构

```
RECOVER/
├── files/             ← C1/C2/C6 恢复的数据文件 (含 ino 编号或 carve 位置)
├── symlinks/          ← C7 + sf-symlink 目标路径
├── xattr/             ← C7 xattr leaf + remote 值
├── cow_blocks/        ← E3 CoW staging 段 dump
├── tree/              ← M4 合成的目录树（软链到 files/...）
├── raw/               ← G4 物理段聚合输出（seg_AG{n}_off{startblk}_len{N}.bin）
├── manifest.json      ← 统一恢复清单 (含 ino, type, size, path, channel stats)
├── refcount_dump.txt  ← D2 reflink 共享段 + CoW 段
├── rmap_dump.txt      ← C5 RMAP 反向映射
├── journal_scan.txt   ← C4 journal 扫描结果
└── .checkpoint        ← M8 per-pass 续跑状态（成功后清理）
```

## 构建

### 依赖

```bash
# Ubuntu 24.04
sudo apt install build-essential meson ninja-build pkgconf \
                 libuuid1 uuid-dev libblkid-dev libdevmapper-dev
```

### 编译

```bash
meson setup build
meson compile -C build
# 二进制：build/db/xfsrecover
```

R3 之后用 meson 替换了 autotools。`make` 不再可用；老的 `configure` / `Makefile` 都已删除。

### 部署到测试服务器

```bash
rsync -avz --exclude=.git --exclude=build ./ ubuntu@<host>:/mnt/work/xfs_recover/
ssh ubuntu@<host> 'cd /mnt/work/xfs_recover && rm -rf build && meson setup build && meson compile -C build'
```

## 使用

```bash
sudo ./db/xfsrecover [options] <device>

Options:
  -r           扫描 freed inode slot（在 dirty FS 上提升召回率）
  -s           严格 dinode 校验（uuid + di_ino 自识别）
  -q           安静模式（抑制 per-block VERBOSE 输出）
  -J           跳过 journal scan
  -R           跳过 journal-replay（M11，强制使用盘上 stale 字段）
  -P           跳过全盘 dinode magic 扫描（Pass 7 / G2）
  -X           跳过连续段聚合扫描（Pass 8 / G4）
  -o <dir>     输出目录（默认 ./RECOVER）
  -N           不读/写 .checkpoint（不续跑）
  -h, --help
  -V, --version
```

### 推荐参数

```bash
# 一般场景（默认含 G2/G4 全盘扫描兜底，500GB 约 80 min）
sudo ./db/xfsrecover -q -r -s /dev/sdb1

# 大盘 + 可中断续跑
sudo ./db/xfsrecover -q -r -s -o /mnt/recovery/out /dev/sdb1
# 中断后再次运行同样命令会自动从 .checkpoint 续跑

# 跳过 journal（已知 journal 区损坏时）
sudo ./db/xfsrecover -q -r -s -J /dev/sdb1

# 快速模式（跳过 G2 + G4 物理扫描，~30 min on 500GB）
# 仅当确信文件没经过 clean rm + clean umount 时使用
sudo ./db/xfsrecover -q -r -s -P -X /dev/sdb1
```

## 测试

测试脚本位于 `testfw/`，所有用例已纳入 git。每个里程碑对应一个 cases/ 子目录：

```
testfw/
├── lib_xfs_test.sh         ← 通用 helper（mkfs/mount/record/verify）
├── lib/common.sh           ← 设备 tier、size matrix、case 框架
├── run_all.sh              ← 统一回归驱动器
├── local-run.sh            ← 本机 loopback 测试入口
└── cases/
    ├── M0/   smoke + baseline
    ├── M1/   freed scan / strict verify / size matrix
    ├── M2/   sparse holemask / AGFL / dirty / size tier
    ├── M3/   bb_owner attribution / BMBT injection
    ├── M4/   sf-dir / sf-symlink / path-tree / sf injection
    ├── M5/   no-segfault / journal DEXT
    ├── M6/   dir3 hash-node / multi-block carving / dedup
    ├── M7/   refcountbt / reflink share / RMAP COW
    ├── M8/   CLI / checkpoint resume / progress
    ├── M9/   RMAP→BMBT rebuild / extreme corrupt
    ├── M11/  journal-aware inode replay (stale on-disk fields)
    └── Mall/ vdb3 综合（多 milestone 联动）
```

### 运行（生产测试服 — 默认配置）

```bash
# 全量回归 (~30 min on vdb1 10G)
bash testfw/run_all.sh

# 单里程碑
bash testfw/run_all.sh M5

# 单用例
bash testfw/cases/M9/tc_M90_rmap_rebuild.sh
```

### 运行（本机 / CI — env-var 驱动）

测试框架完全 env-var 化，支持任意主机 / 设备布局：

```bash
# 本机用 loopback 文件 + 256 MB 小盘跑 M0 smoke（不需要真盘）
bash testfw/local-run.sh M0

# 自定义大小 + 多个 milestone
SIZE_MB=512 bash testfw/local-run.sh M0 M5

# 完全自定义环境
WORK=/var/lib/xfsrecover \
TOOL=/usr/local/bin/xfsrecover \
DEV_TINY=/dev/loop42 \
TARGET_MNT=/mnt/recovery_test \
ALLOWED_DEVS="/dev/loop42" \
bash testfw/run_all.sh M0
```

可用 env-var 见 `testfw/run_all.sh` 头部注释。

回归矩阵：

| Milestone | 用例数 | Status |
|---|---:|---|
| M0 | 2 | ✅ |
| M1 | 3 | ✅ |
| M2 | 4 | ✅ |
| M3 | 2 | ✅ |
| M4 | 4 | ✅ |
| M5 | 2 | ✅ |
| M6 | 3 | ✅ |
| M7 | 3 | ✅ |
| M8 | 3 | ✅ |
| M9 | 2 | ✅ |
| M11 | 1 | ✅ |
| **合计** | **29** | **PASS** |

## 文档

### 用户面向
- `README.md`         — 本文（特性 / 编译 / 使用 / 测试）
- `docs/PROJECT_STRUCTURE.md` — 完整目录树与文件统计

### 设计 / 蓝图
- `PLAN.md`           — 9 个里程碑设计与实现计划
- `TEST_RESULTS.md`   — 各里程碑测试结果与召回率
- `docs/M11-journal-replay.md` — ✅ journal-aware inode field replay
- `docs/G2-G3-G4-physscan.md`  — ✅ 全盘 dinode + 连续段聚合兜底
- `docs/M10-rmap-consistency.md` — 📌 待实现：RMAP 一致性交叉校验
- `docs/M5_JOURNAL_BUG_TODO.md`  — 历史 M5 segfault 调研（已修复，归档）

### 重构 / 工程化
- `docs/refactor-plan.md`     — 抽离独立项目的总规划（D2 → D3 路径）
- `docs/refactor-progress.md` — R1-R6 阶段执行进度
- `docs/db-min-deps.md`       — R1.3 nm 实证闭包分析方法论

## 已知限制 / 推迟项

| 项 | 推迟原因 |
|---|---|
| **B5 parent pointer** | 需要 kernel ≥ 6.13 + xfsprogs ≥ 6.13；Ubuntu 24.04 (kernel 6.8 / xfsprogs 6.6) 不支持，等 OS 升级 |
| **E2 realtime subvolume** | 需要 rt 设备硬件配置（loopback rtdev 或独立块设备） |
| **F1/F2 批量 pread 优化** | Pass 3 当前 ~24 MB/s（4K pread iodepth=1）。100G 需 ~12 min，500G ~1 h，2T ~4 h。可通过批量 pread 或 iodepth=32 提升 ~10×。M8 已落地 checkpoint 续跑机制缓解长时任务问题，性能优化等真正大盘瓶颈触发再做 |

## 服务器信息（团队内部）

| 项目 | 值 |
|---|---|
| 主机 | ubuntu@101.33.207.161 |
| 设备规划 | vdb1=10G(单元) · vdb2=100G(端到端) · vdb3=500G(大盘) · vdb4=2T(压力) · vdb5=7.4T(终极) |
| 工作目录 | /mnt/work |
| 二进制 | /mnt/work/xfs_recover/build/db/xfsrecover |
| 测试脚本 | /mnt/work/testfw/cases/ |
| 日志归档 | /mnt/work/logs/ |
| 恢复输出 | /mnt/work/recover_out/ |
