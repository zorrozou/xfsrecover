# 2026-11 迭代进展记录

> 规划见 [plan-2026-11.md](plan-2026-11.md)。本文按时间顺序记录每一步做了什么、怎么测、结果如何。所有数字均来自测试服实测。

## 环境（2026-11-03）

| 项目 | 内容 |
|---|---|
| 测试服 | Ubuntu 26.04 LTS，Linux 7.0.0-30-generic，8 vCPU / 15 GiB，xfsprogs 6.18.0，GCC 15.2.0，Meson 1.10.1 |
| mkfs.xfs 6.18 默认特性 | crc=1 finobt=1 sparse=1 rmapbt=1 reflink=1 bigtime=1 inobtcount=1 nrext64=1，exchange/metadir/parent=0 |
| 原始数据 | `/dev/vdb` → `/data`（ext4，只读对照，约 218 GiB / 68.8 万文件） |
| 黄金副本 | VG `vgrec`（vdc+vdd）thin pool（`discards=ignore`，`-Zn`），`master` 400 GiB XFS 卷：`cp -a /data/zorrozou_home` |
| 中等数据集 | thin 卷 `midmaster` 40 GiB：从原始数据挑选 linux 源码、Movies、Documents 及若干中文名目录，约 17 GiB |
| 原始哈希 | `/data1/gt_master.tsv`、`/data1/gt_mid.tsv`：相对路径、大小、SHA-256、黄金副本 inode 号（快照共享 inode 号，可按 inode 精确归属） |
| 输出盘 | vde → `/data1`、vdf → `/data2`（XFS） |

场景通过 thin 快照构造（`testfw/large/scenario.sh`），每个场景独立快照、互不影响；工具以只读方式读快照设备，输出写到 `/data1` 或 `/data2`，评估用 `testfw/large/evaluate.py`。

## 第 0 步：起点评估与实验（2026-11-03）

1. **克隆与构建**：`ac91aa7` 在测试服构建通过，6 组单元测试通过。
2. **实验 E1（活文件重复导出）**：2 GiB 镜像写 25 个文件、**不删除**，工具输出 77 个文件（`files/` 27 MiB + `raw/` 12 MiB），实际数据仅约 9 MiB。原因：G2 全盘扫描把每个活 inode 当作"陈旧副本"导出；Pass 6 对 rmapbt 每个 owner 重建；C4 对日志中每个 inode 输出快照；G4 导出全盘所有非零段。
3. **实验 E2（新内核删除后 inode 状态）**：Linux 7.0 删除文件并卸载后，空闲 inode 的 mode/size/nextents 为 0，数据 fork **全部清零**。注意 `xfs_db "type data"` 打印的是整个 inode cluster 起始处，最初误读为残留目录项，改用 dd 直接读 inode 后确认。
4. **实验 E3（删除后仍存在的元数据证据）**：4 GiB 镜像 40 目录 × 100 文件，`rm -rf` + 卸载后扫描：
   - 4000 个已删除 inode 中 **3428 个（86%）** 在已释放的 RMAP 叶块或叶块 numrecs 之后的槽位里仍有 `(owner, 偏移, 起始块, 长度)` 记录；
   - 已释放目录数据块中 **4000/4000** 个目录项名字和完整 inode 号可解析。
5. **基线回归**：原 testfw 中 M9/M11 用例写死 `/mnt/work` 路径，在新环境 41 个直接失败；修正路径后，旧代码仍有 13 个失败，原因分为：环境缺依赖（mariadb）、用例过时（审查已移除的 Pass 3 断点续跑仍在断言）、用例构造错误（attr 本地值字节不在块内）、以及真实缺陷（V5 文件系统 features2 的 CRC 位被误报为未知特性）。

## 第 1 步（P1）：大规模正确性与可扩展性

### 改动

| 问题 | 修改 |
|---|---|
| 活文件被 G2/C4/C5/G4 重复导出 | Pass 2 登记存活 inode（ino→generation）；G2 跳过同代存活或已恢复的 inode；C4 跳过同代存活 inode；Pass 6 跳过存活 owner；RMAP 孤儿 BMBT 分派不再处理存活 owner；`rmap_dump.txt` 不再列出存活 inode 的记录 |
| G4/G2 全盘读两遍且包含活数据 | Pass 3 改为**一次顺序扫描空闲空间**（bnobt 空闲区 + AGFL；bnobt 不可读的 AG 整体纳入并报告；raw 模式为整盘），同时完成：元数据 magic 分派、dinode 副本收集（G2）、签名命中记录（C6）、非零段记录（G4）。G2 在 Pass 7 处理收集到的副本和日志区；C6 与 G4 在 Pass 8 发射，此时所有 inode 通道的块认领已完成 |
| 雕刻越界 | 雕刻长度不超过签名所在空闲区，也不进入已被其他通道恢复的块；格式声明的长度超出可用空间时标记 PARTIAL |
| 删除判定误报 | 移除"atime 为 0 即删除"的规则：已分配且有链接的 inode 一律视为存活；`slot_free` 由 inobt 传入，空闲槽位仍带 mode 的才视为未清理的已删除 inode |
| O(N²) 线性查找 | 目录名索引、RMAP owner 集合改为哈希表；块认领改为按需分配的稀疏位图（每块 1 bit，按 2^20 块分片） |
| 大文件逐块读 | 数据写出按 1 MiB 批量读；读错误时逐块抢救，坏块留空洞且不计入恢复字节，结果标 PARTIAL |
| 输出失败仍返回 0 | 统计输出侧错误（open/write/rename/fclose），任何输出错误使退出码为 2；输出盘 ENOSPC/EDQUOT 时停止继续写 |
| 特性位误报 | 以 Linux 7.0 `xfs_format.h` 为准建立特性位名称表（含 EXCHRANGE/PARENT/METADIR/ZONED），V5 不再误报 CRC 位；NEEDSREPAIR 单独提示损坏 |
| 测试框架 | 用例路径改由 `XFSR_BASE`/`TOOL` 决定；新增 `xfsrecover-fi` 故障注入测试二进制（只用于测试，强制包含 `test/fault_inject.h` 把 malloc/pread/write/rename 等改为可在第 N 次调用失败的包装）；新增 F1 故障矩阵用例与 `testfw/coverage.sh` |

### 验证

- 单元测试 7/7 通过（新增 `test_space.c`：位图跨分片、整字/部分字掩码、越界裁剪、区间排序合并）。
- E1 复测：活文件系统**输出 0 个文件**（原 77 个）；删除 3 个文件后恰好输出 3 个，SHA-256 全部一致。
- 故障注入（F1 故障矩阵，22 种 libc 调用 × 26 个失败点）：全部正常结束，无崩溃无挂死；输出写失败时退出码为 2。
- 回归：71 通过、1 跳过（`tc_G4_v3` 需要 ≥16 GiB 设备，loop 镜像不足时以退出码 77 标记跳过）。
- 修正的旧用例缺陷：路径写死 `/mnt/work`；注入的 dinode 没有重算 CRC，`-s` 下被正确拒绝；NREXT64 用例把 64 位计数写在 byte 76（应为 byte 24）；V4 inobt 用了 V5 的 magic；mariadb 受 AppArmor 限制；attr 用例的本地值不在块内。
- 发现并修复的真实缺陷：V4 文件系统 inode chunk 不一定按 64 对齐，原代码只扫第一个 chunk（300 个文件只扫到 64 个 inode）；V5 上 features2 的 CRC 位被误报为未知特性；真实 InnoDB 表空间第 0 页的校验和不为 0，原签名永远匹配不上。

### 中等数据集场景（P1，`midmaster` 快照，150,504 文件 / 17.1 GiB）

| 场景 | 旧版 ac91aa7 | P1 | 说明 |
|---|---|---|---|
| rm -rf + 卸载 | 99.81%，输出 131 GB（111 GB 重复），861 s | 99.81%，输出 18.5 GB，259 s | 279 个未恢复的全部是 0 字节文件 |
| rm -rf + 等待 3 分钟 | — | 99.81% | |
| rm -rf + 再挂载 | — | 99.81% | |
| 超级块清零 | 需 `-F` | **100%** | 自动使用备份超级块 + 抢救模式 |
| 所有 AG 头清零 | — | 99.85% | |
| 格式化为 ext4 | — | 95.4% | |
| 删 10% + 写 5 GiB | — | 12.7% | 日志被冲掉，仅剩 C4 → P2 解决 |
| mkfs.xfs 重新格式化 | — | 0.2% | 旧 UUID 被过滤 → P2 解决 |

## 第 2 步（P2）：删除文件的元数据证据与重格式化

### 改动

| 能力 | 实现 |
|---|---|
| C8 证据重建 | 新增 `recover_evidence.c`：按 inode 收集已删除文件的 extent 证据——空闲空间中的 rmapbt 旧叶块、存活 rmapbt 叶块 numrecs 之后的槽位、V5 孤儿 BMBT 叶块（按 `bb_owner` 汇总，不再每个 extent 输出一个碎片）、未清零的空闲 inode 数据 fork；只保留仍为空闲的块，被重新分配的部分留空并标 PARTIAL；文件大小优先取日志中已提交的大小，否则按"EOF 块尾部被页缓存清零"估算并标 `size_estimated` |
| 已删除目录项 | 解析目录数据块空闲区中残留的目录项（名字、ftype、inode 号；区段首项的 inode 高 32 位被 freetag 覆盖，大文件系统上丢弃）；存活名字优先；空闲空间中的目录块若其 owner 已被复用，路径在该处截断为 `ino<N>.old` |
| 目录与符号链接 | 无 inode 的映射若含目录 leaf/free 段（≥32 GiB 偏移）或首块为目录/符号链接 magic，则不当作普通文件导出（Pass 6 同样处理） |
| 重格式化 | 新增 `recover_prevfs.c`：扫描中记录 CRC 正确、UUID 属于其他 XFS 的 dinode/目录/rmap/BMBT 块位置和残留旧超级块；按 UUID 分组，用"inode 号与物理位置一致的 dinode 数"在当前几何、旧超级块和推断出的 AG 大小之间择优（AG ≥16 MiB 排除伪解）；切换到旧几何和独立命名空间后按 G2/C3/C8 重建，输出 `files/prev<N>_*`、`tree/prev<N>/...`，清单带 `previous_fs` |
| 父目录名丢失 | 目录自身名字丢失（如 inode 被新 mkfs 覆盖）时用 `ino<N>` 作为路径段，保留目录分组 |

### 验证

- 单元测试：`test_metadata` 新增已删除目录项用例（区段首项 inode 高位丢失、名字含 `/` 拒绝、存活名优先、大文件系统丢弃不完整 inode 号）。
- F20：9 种格式（PNG/GIF/JPEG/BMP/WAV/PDF/ZIP/SQLite/MP4 含 64 位 box）仅靠雕刻全部字节级一致。
- F21：27 项命令行、输出安全、配额、无超级块 raw 模式检查全部符合预期。
- F22：重格式化（相同/不同 AG 数）60/60 一致且路径正确；rm 后 `shutdown -f` 60/60；无 rmapbt、跳过日志时 300 段碎片 BTREE 文件仅凭孤儿 BMBT 字节级重建；`-A` 60/60 含路径。
- 实验 E5（4000 文件 rm -rf 后大量元数据操作冲掉日志）：P1 3941/4000 → P2 3999/4000。
- 中等数据集：删 10% + 写 5 GiB **12.7% → 99.8%**（15019/15050，无归属输出 7 GB → 14 MB）；mkfs.xfs 重格式化 **0.2% → 99.8%**（150225/150504，完整原路径 93%）。
- 发现并修复：首版几何推断选中了每 AG 16 块的伪解；重格式化后旧目录被 C8 当作 64 GiB 稀疏文件导出。
