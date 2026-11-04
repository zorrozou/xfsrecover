# xfsrecover — XFS 数据恢复工具

恢复 XFS 文件系统上误删除或元数据损坏的文件。8 遍扫描 × 7 个恢复通道，元数据路径与物理兜底层层互补——只要 inode 字段 / journal commit / RMAP / 物理 byte 残留至少一个完整，删除或损坏的文件就有机会恢复。

> 2026-10 正确性审查、修复依据与验证范围见 [`docs/audit-2026-10.md`](docs/audit-2026-10.md)。2026-11 迭代（真实大盘、多种丢失场景）的规划与逐步进展见 [`docs/plan-2026-11.md`](docs/plan-2026-11.md)、[`docs/progress-2026-11.md`](docs/progress-2026-11.md)。旧测试报告是历史数据，不代表当前版本的恢复保证。
>
> 详细的恢复召回率见 [`docs/recovery-results.md`](docs/recovery-results.md)；技术架构见 [`docs/architecture.md`](docs/architecture.md)。

## 功能概览

### 恢复路径与证据

| 路径 | 适用场景 | 实现 |
|---|---|---|
| Pass 2 inobt | 干净 unmount 但 inode 未清空（罕见） | M1 |
| Pass 5 journal DEXT | fsync 过的文件 + journal 未绕圈覆盖 | M5 ★ |
| Pass 5 journal replay | 盘上 inode 字段 stale（journal LSN 更新） | M11 ★ |
| Pass 6 RMAP→BMBT | inode 物理损坏 / journal 已覆盖 | M9 ★ |
| **Pass 7/8 物理扫描兜底** | **clean rm + clean umount（XFS 设计天花板）** | G2 + G4 ★★ |

这些路径提供不同来源的候选。只有与独立保存的原始哈希一致，才能确认内容相同；工具自身输出的 `UNVERIFIED` 不等于完整恢复。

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
Pass 2   inobt walk → C1 inode 恢复 + 存活 inode 登记；空闲槽位中未清理的 dinode 留待 Pass 7
Pass 3   一次顺序扫描空闲空间（bnobt 空闲区 + AGFL；bnobt 损坏的 AG 整体纳入；raw 模式为整盘）
         同时完成：元数据 magic 分派（C2/C3/C7）、dinode 副本收集、签名命中记录、非零段记录
Pass 4   rmapbt walk → C5 + 非存活 owner 的孤儿 BMBT 分派
Pass 4.5 refcountbt walk → reflink 共享段 + CoW staging
Pass 5   journal scan → 已提交事务 → C4；日志中晚于盘上刷写的 unlink 使"看似存活"的 inode 按已删除处理
Pass 6   RMAP→BMBT extent 重建 → 只针对 inode 不存活/不可读的 owner (G1)
Pass 7   dinode 副本（空闲空间、空闲槽位、日志区）→ 只保留仍在空闲空间中的 extent (G2)
Pass 8   签名雕刻 (C6) + 空闲空间非零段 (G4)：在所有 inode 通道认领块之后发射，不重复输出
```

存活文件（已分配且有链接的 inode）默认不会被任何通道导出；文件系统无法挂载时用 `-A` 导出全部文件。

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
| `-r` | 兼容保留：空闲 inode 槽位现在总是会检查 |
| `-A` | 抢救模式：同时导出存活文件（含真实路径），用于无法挂载的损坏文件系统；主超级块失效或 AG 头（AGF/AGI）损坏时自动开启 |
| `-s` | 严格元数据校验（CRC、UUID、inode/owner、结构边界） |
| `-q` | 安静模式（抑制 per-block VERBOSE） |
| `-J` | 跳过 journal scan (Pass 5) |
| `-R` | 已有同 generation 的 C1 结果时，不额外输出更新的 journal 候选 |
| `-P` | 跳过陈旧 dinode 副本处理 (Pass 7 / G2) |
| `-X` | 跳过空闲空间非零段输出 (Pass 8 / G4) |
| `-F` | force：主超级块非法且找不到备份超级块时，以伪造几何跑物理扫描 |
| `-a/-b/-i` | raw 模式几何覆盖（agcount / blocksize / inode size，配合 `-F`） |
| `-T <rtdev>` | realtime 设备路径（恢复 rt inode extent）；有 realtime 文件但未给出时退出码为 2 |
| `-L <logdev>` | 外部日志设备（使用外部日志的文件系统才需要） |
| `-M <MiB>` | 限制复制的数据字节数（稀疏逻辑大小、清单和诊断文本不计入） |
| `-o <dir>` | 输出目录（默认 `./RECOVER`） |
| `-N` | 不读/写 `.checkpoint`（当前重启均重建扫描状态） |
| `-h / -V` | 帮助 / 版本 |

**超级块损坏/重新格式化**：主超级块非法时，工具先按 mkfs 的默认几何规则在各 AG 起点查找备份超级块（必要时在前 64 GiB 内顺序查找）。找到且设备上没有其他文件系统签名时，用备份超级块跑完整的结构化恢复并自动开启 `-A`；设备已被格式化为其他文件系统（libblkid 识别 ext4/btrfs 等）时，用原 XFS 几何做物理扫描。

**退出码**：0 成功；1 无法开始（参数、设备或超级块问题）；2 已完成扫描但结果不完整（输出错误如输出盘写满，或缺少 `-T` 导致 realtime 文件被跳过）。

**被截断或覆盖的文件**：文件被截断或内容被替换（`: > f`、`O_TRUNC`、`truncate`）后，inode 仍然存活，但旧内容所在的块已释放。工具从日志（C4）和陈旧 RMAP 记录（C8）找到旧映射，把仍为空闲的部分导出为 `tree/<路径>.prior`，清单标 `prior_version`。只截断了一部分时，留在活文件中的部分在输出里是空洞，结果标 PARTIAL。

**估算大小**：没有任何元数据记录文件大小时（如日志已被覆盖的已删除文件），按最后一个非零字节估算，清单中标 `size_estimated`；原文件以零字节结尾时估算偏短，真实大小不超过 `size_max`。

**TRIM/discard**：SSD 或 thin 卷上 `mkfs`（默认 discard）、`fstrim`、`-o discard` 挂载会真正清除空闲块，被清除的数据无法恢复；工具发现空闲空间几乎全为零时会给出提示。

**分区表丢失**：整盘上找不到超级块时，会在前 64 GiB 内查找偏移处的 XFS（需要 root，用只读 loop 设备访问）。

**重新格式化**：旧文件系统的残留（dinode、目录块、rmapbt/BMBT 块）在新文件系统的空闲空间里。旧文件系统可以是 V4 或 V5，块大小、inode 大小、AG 数、大小都可以与新的不同：几何从残留旧超级块、CRC 覆盖长度、inode 号与位置、目录项推断。输出为 `files/prev<N>_*`、`tree/prev<N>/...`。mkfs 清零设备开头并覆盖第一个 AG 的部分区域，这些文件和上层目录的名字通常无法恢复。

**不要先运行 `xfs_repair`**：修复会清空日志（`-L`）并重建元数据，文件少、删除时间近时可能因此失去全部映射和文件名，只剩 `raw/` 中无法拆分的数据段。请先恢复，或先做镜像。

**读错误**：盘上有坏块时继续恢复，无法读取的块在输出中是空洞，受影响的文件标 PARTIAL，结束时汇总并以退出码 2 表示不完整。盘正在损坏时，建议先用 `ddrescue` 做镜像，再对镜像恢复（可以直接把镜像文件作为输入），避免反复读盘加重损坏。

**分区起点或长度错误**：分区重建时起点偏后（文件系统头部不在设备内）时，超级块后一扇区的 AGF 记录了所在 AG 号，由此算出缺失的长度，用只读 device-mapper 设备（需要 root 和 `dmsetup`）把缺失部分补零后恢复，地址都对得上；起点偏前或是老式 63 扇区起点时，通过只读 loop 恢复。设备比文件系统短时给出提示。缺失部分的内容无法恢复，这两种头尾缺失的情况退出码都是 2。

### 推荐参数

```bash
# 误删除（默认只导出已删除/丢失的文件，不复制存活文件）
sudo ./build/db/xfsrecover -q -o /path/to/out /dev/sdb1

# 文件系统损坏、无法挂载：导出全部文件（含真实路径）
sudo ./build/db/xfsrecover -q -A -o /path/to/out /dev/sdb1

# 快速模式（跳过 G2 与 G4）
sudo ./build/db/xfsrecover -q -P -X -o /path/to/out /dev/sdb1

# 超级块损坏 / 重格式化：先直接运行；找不到备份超级块时再加 -F
sudo ./build/db/xfsrecover -q -o /path/to/out /dev/sdb1
```

源设备以只读方式打开；输出应位于独立文件系统。工具拒绝输出到源块设备承载的文件系统，或把源镜像放在输出目录中。恢复文件使用私有权限创建。

C1/C4/C5 按逻辑 offset 重建稀疏文件，unwritten 区读为零。I/O、映射或配额导致的不完整结果以 `.partial` 和 `PARTIAL` 标识。C4 文件名包含 generation/LSN；C5 标记 `size_estimated`，不能从 RMAP 推断原文件精确 EOF。`file` 始终指向数据文件，`tree` 是可选的路径候选。

## 输出结构

```
RECOVER/
├── files/             C1/C2/C6 恢复的数据文件（含 ino 或 carve 位置）
├── symlinks/          C7 + sf-symlink 目标路径
├── xattr/             C7 xattr leaf + remote 值
├── cow_blocks/        CoW staging 段 dump
├── tree/              合成的目录树（软链到 files/...）
├── raw/               G4 空闲空间中未被其他通道认领的非零段（seg_AG{n}_off{agbno}_len{N}.bin）
├── manifest.json      统一恢复清单（ino / type / size / path / channel stats）
├── refcount_dump.txt  reflink 共享段 + CoW 段
├── rmap_dump.txt      C5 RMAP 反向映射
├── journal_scan.txt   C4 journal 扫描结果
└── .checkpoint        进度记录（重启重新扫描；成功后清理）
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
| [docs/G2-G3-G4-physscan.md](docs/G2-G3-G4-physscan.md) | G2/G4 物理兜底专题 |
| [docs/M11-journal-replay.md](docs/M11-journal-replay.md) | M11 journal replay 专题 |

`docs/archive/` 保留被取代的历史文档供备查。`docs/internal.md` 为团队内部服务器/设备信息。

## 许可

基于 xfsprogs，GPL-2.0 / LGPL-2.1（见 `LICENSES/`）。产品代码在 `db/`，vendored libxfs/libxlog/libfrog 来自 xfsprogs 上游。
