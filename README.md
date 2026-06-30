# xfsrecover — XFS 数据恢复工具

恢复 XFS 文件系统上误删除或元数据损坏的文件。8 遍扫描 × 7 个恢复通道，元数据路径与物理兜底层层互补——只要 inode 字段 / journal commit / RMAP / 物理 byte 残留至少一个完整，删除或损坏的文件就有机会恢复。

> 详细的恢复召回率见 [`docs/recovery-results.md`](docs/recovery-results.md)；技术架构见 [`docs/architecture.md`](docs/architecture.md)。

## 功能概览

### 五种 sha256 一致的恢复路径

| 路径 | 适用场景 | 实现 |
|---|---|---|
| Pass 2 inobt | 干净 unmount 但 inode 未清空（罕见） | M1 |
| Pass 5 journal DEXT | fsync 过的文件 + journal 未绕圈覆盖 | M5 ★ |
| Pass 5 journal replay | 盘上 inode 字段 stale（journal LSN 更新） | M11 ★ |
| Pass 6 RMAP→BMBT | inode 物理损坏 / journal 已覆盖 | M9 ★ |
| **Pass 7/8 物理扫描兜底** | **clean rm + clean umount（XFS 设计天花板）** | G2 + G4 ★★ |

五条路径相互兜底。

### 7 个恢复通道

| 通道 | 说明 |
|---|---|
| C1 inode | inobt 遍历，5 级删除置信度，extent map 提取 + LOCAL fork 解码（sf-dir / sf-symlink） |
| C2 BMBT | 孤儿 BMBT 块识别 + `bb_owner` 反向归属 |
| C3 目录 | data block + LEAF/LEAFN/NODE/FREE 全 magic + `dir3.owner` 提取 |
| C4 journal | iclog cycle data 还原 + DEXT/DBROOT/DDATA 解码 + C1 流程注入 |
| C5 RMAP | 全 AG rmapbt walk + INODE 孤儿 dispatch + 重建 BMBT |
| C6 文件签名雕刻 | 20+ 种签名 + 多块跟踪（终止符 / 头部长度 / mp4 box walk） |
| C7 扩展属性 | symlink 目标 + V4/V5 attr leaf + remote xattr + `da3_blkinfo.owner` |

### 8 遍扫描架构

```
Pass 1   AG 头部 (AGF + AGI + AGFL)
Pass 2   inobt walk → C1 inode 恢复 + sparse holemask
Pass 3   BNO 自由空间扫描 → magic dispatch 到 C2/C3/C6/C7
Pass 4   rmapbt walk → C5 + 孤儿 BMBT/INODE dispatch
Pass 4.5 refcountbt walk → reflink 共享段 + CoW staging
Pass 5   journal scan → cycle data 还原 + CIL 解码 → 注入 C1
         + M11 journal-aware replay (LSN > on-disk → override)
Pass 6   RMAP→BMBT extent 重建 → 兜底拯救物理损坏 inode (G1)
Pass 7   全盘 dinode magic 扫描 → 捞 inobt-forgotten + journal 残留 (G2)
Pass 8   全盘连续非 0 段聚合 → photorec 风格兜底，无签名约束 (G4)
```

### 元数据归属与 reflink 感知

每个恢复文件在 manifest 中带 `ino`（C1/C4 读 `di_ino`；C2 取 `bb_owner`；C3 取 `dir3.owner`；C5 取 `rm_owner`；C7 取 `da3_blkinfo.owner`），经 `dir_entries[]` + `parent_ino` 链合成 `tree/<path>/<file>` 软链结构。refcountbt 中 `refcount > 1` 的 reflink 共享段与 CoW staging 段单独识别，跨通道 `claimed[]` 区间集去重防止同一物理段输出多份。

## 构建

```bash
# Ubuntu 24.04 依赖
sudo apt install build-essential meson ninja-build pkgconf \
                 libuuid1 uuid-dev libblkid-dev libdevmapper-dev

meson setup build
meson compile -C build
# 二进制：build/db/xfsrecover
```

## 使用

```bash
sudo ./build/db/xfsrecover [options] <device>
```

| 选项 | 说明 |
|---|---|
| `-r` | 扫描 freed inode 槽位（dirty FS 上提升召回率） |
| `-s` | 严格 dinode 校验（uuid + di_ino 自识别） |
| `-q` | 安静模式（抑制 per-block VERBOSE） |
| `-J` | 跳过 journal scan (Pass 5) |
| `-R` | 跳过 journal-replay（强制使用盘上 stale 字段） |
| `-P` | 跳过全盘 dinode magic 扫描 (Pass 7 / G2) |
| `-X` | 跳过连续段聚合扫描 (Pass 8 / G4) |
| `-F` | force：SB magic 非法时仍跑物理扫描（重格式化 / 异种 FS / SB 损坏） |
| `-a/-b/-i` | raw 模式几何覆盖（agcount / blocksize / inode size，配合 `-F`） |
| `-T <rtdev>` | realtime 设备路径（恢复 rt inode extent） |
| `-M <MiB>` | 限制恢复输出上限 |
| `-o <dir>` | 输出目录（默认 `./RECOVER`） |
| `-N` | 不读/写 `.checkpoint`（不续跑） |
| `-h / -V` | 帮助 / 版本 |

### 推荐参数

```bash
# 一般场景（默认含 G2/G4 全盘兜底）
sudo ./build/db/xfsrecover -q -r -s /dev/sdb1

# 大盘 + 可中断续跑（中断后重跑同命令自动从 .checkpoint 续）
sudo ./build/db/xfsrecover -q -r -s -o /path/to/out /dev/sdb1

# 快速模式（跳过 G2+G4 物理扫描，仅当确信没经过 clean rm + clean umount 时）
sudo ./build/db/xfsrecover -q -r -s -P -X /dev/sdb1

# SB 损坏 / 重格式化 / 异种 FS
sudo ./build/db/xfsrecover -q -F /dev/sdb1
```

## 输出结构

```
RECOVER/
├── files/             C1/C2/C6 恢复的数据文件（含 ino 或 carve 位置）
├── symlinks/          C7 + sf-symlink 目标路径
├── xattr/             C7 xattr leaf + remote 值
├── cow_blocks/        CoW staging 段 dump
├── tree/              合成的目录树（软链到 files/...）
├── raw/               G4 物理段聚合输出（seg_AG{n}_off{startblk}_len{N}.bin）
├── manifest.json      统一恢复清单（ino / type / size / path / channel stats）
├── refcount_dump.txt  reflink 共享段 + CoW 段
├── rmap_dump.txt      C5 RMAP 反向映射
├── journal_scan.txt   C4 journal 扫描结果
└── .checkpoint        per-pass 续跑状态（成功后清理）
```

## 测试

```bash
# 本机 loopback 跑回归（无需真盘）
bash testfw/local-run.sh M0
SIZE_MB=512 bash testfw/local-run.sh M0 M5

# 生产测试服全量回归
bash testfw/run_all.sh
bash testfw/run_all.sh M5            # 单里程碑
```

完整测试方法（确定性注入回归 + 场景召回率矩阵）见 [`docs/testing.md`](docs/testing.md)。

## 文档

| 文档 | 内容 |
|---|---|
| [docs/architecture.md](docs/architecture.md) | 8 遍扫描架构 / 7 通道 / XFS 结构参考 |
| [docs/development.md](docs/development.md) | 开发历程（里程碑 / 重构 / 改进轮） |
| [docs/testing.md](docs/testing.md) | 测试方法与运行 |
| [docs/recovery-results.md](docs/recovery-results.md) | 召回率结果汇总 |
| [docs/roadmap.md](docs/roadmap.md) | 已知限制与待办 |
| [docs/project-structure.md](docs/project-structure.md) | 目录树与代码量 |
| [docs/g2-g3-g4-physscan.md](docs/g2-g3-g4-physscan.md) | G2/G4 物理兜底专题 |
| [docs/m11-journal-replay.md](docs/m11-journal-replay.md) | M11 journal replay 专题 |

`docs/archive/` 保留被取代的历史文档供备查。`docs/internal.md` 为团队内部服务器/设备信息。

## 许可

基于 xfsprogs，GPL-2.0 / LGPL-2.1（见 `LICENSES/`）。产品代码在 `db/`，vendored libxfs/libxlog/libfrog 来自 xfsprogs 上游。
