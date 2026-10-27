# 测试方法与运行

本文说明 xfsrecover 的两类测试——确定性注入回归（`testfw/`）与场景召回率矩阵（`testfw/recovery_matrix/`）——以及如何在本机/服务器运行。召回率结果见 `recovery-results.md`。

## 一、确定性注入回归（testfw/）

每个里程碑对应一个 `cases/M{x}/` 子目录，用统一的"确定性块注入"方法验证各通道：mkfs 干净 FS → mount 写 dummy → sync/rm/umount（初始化 BNO tree）→ 计算 `AG_BLOCKS + offset`（AG 1 高 agbno）→ `dd` 注入合成块 → 跑 xfsrecover → 断言对应通道检测到。不同通道用不同 offset 避免残留碰撞。

```
testfw/
├── lib_xfs_test.sh         通用 helper（mkfs/mount/record/verify）
├── lib/common.sh           设备 tier、size matrix、case 框架
├── run_all.sh              统一回归驱动器（env-var 驱动）
├── local-run.sh            本机 loopback 测试入口（无需真盘）
└── cases/
    ├── M0/ … M9/           里程碑用例（功能验证）
    ├── M11/                journal replay + G4 物理扫描
    ├── M9/                 改进轮注入用例（raw / DB / V4 / feature-flag / 多级 btree …）
    └── Mall/               综合大盘
```

### 审计定义

- **FULL**：恢复文件 sha256 与原始完全一致（元数据路径 C1/M5/G2 精确恢复）。
- **PARTIAL**：在 `RECOVER/files/`（carve）或 `RECOVER/raw/`（G4 段）grep 到 marker（物理兜底，内容可识别但可能不完整/含邻接数据）。
- **MISS**：都未命中。

### 运行（生产测试服 — 默认配置）

```bash
bash testfw/run_all.sh            # 全量回归
bash testfw/run_all.sh M5         # 单里程碑
bash testfw/cases/M9/tc_M90_rmap_rebuild.sh   # 单用例
```

### 运行（本机 / CI — env-var 驱动）

框架完全 env-var 化，支持任意主机 / 设备布局：

```bash
bash testfw/local-run.sh M0                          # 本机 loopback 文件 + 512 MiB 小盘
SIZE_MB=512 bash testfw/local-run.sh M0 M5           # 自定义大小 + 多 milestone
WORK=/var/lib/xfsrecover \
TOOL=/usr/local/bin/xfsrecover \
DEV_TINY=/dev/loop42 \
TARGET_MNT=/mnt/recovery_test \
ALLOWED_DEVS="/dev/loop42" \
bash testfw/run_all.sh M0                            # 完全自定义环境
```

可用 env-var 见 `testfw/run_all.sh` 头部注释：`WORK / LOG_DIR / TOOL / DEV_{TINY,MID,BIG,HUGE,TB} / ALLOWED_DEVS / TARGET_MNT / TESTFW_DIR / SIZE_MB` 等。`local-run.sh` 仅 Linux 可跑（用 `losetup`，macOS/WSL1 不支持），`trap EXIT` 自动清理 loop/mount/tmp。

设备安全：`assert_allowed_dev` 在 mkfs/umount/recover 前白名单校验设备，防止误操作生产盘。

## 二、场景召回率矩阵（testfw/recovery_matrix/）

系统验证不同 FS 大小 × 文件大小 × 文件类型 × 删除场景下的恢复效果。

### 三维矩阵

**FS 大小**：S 2GiB（loop，快）· M 50GiB（大盘单场景）· L 500GiB（终极抽检）。

**场景（数据丢失方式）**：

| 代号 | 场景 | 构造 | 期望主路径 |
|---|---|---|---|
| rm-clean | 误删 + 干净 umount | rm → sync → umount | C1（freed inode 残留 extent）/ M5 journal / G4 |
| rm-dirty | 误删 + 异常停机 | rm → `xfs_io shutdown -f` → `umount -l` | M5 journal DEXT / C1 / G4 |
| reformat-xfs | 被 mkfs.xfs 重格式化 | `mkfs.xfs -K -f`（不清零） | G2 残留 dinode / G4 连续段 |
| reformat-ext4 | 被格式化成 ext4 | `mkfs.ext4 -E nodiscard` | G4 连续段（无 XFS 元数据） |
| sb-corrupt | SB 损坏 | dd 抹零 SB magic | `-F` raw 模式 → G2+G4 |

**文件类型语料（~30 种，7 类）**：代码（.py/.c/.js/.go/.rs/.java/.sh/.json/.xml/.yaml/.toml/.ini）、图片（.png/.jpg/.gif/.bmp/.tiff/.webp/.svg）、视频（.mp4/.mkv/.webm）、压缩（.zip/.tar.gz/.7z/.gz/.xz/.bz2）、数据库（InnoDB .ibd / SQLite .db / Lucene .cfs / PG heap）、配置（.conf/.cfg/.env/.properties）、文档（.pdf/.txt/.html/.csv）。每文件带唯一 marker 便于部分命中。

**大小档**：tiny <4KiB（普通文件仍使用 extent）· small 4KiB–1MiB · medium 1–50MiB · large 50MiB–1GiB（extent 数较多时使用 BMBT）。

### 执行脚本

- `gen_corpus.sh <dir>`：生成语料 + `corpus.manifest`（文件名/类型/大小/sha256/marker）。
- `run_matrix.sh <dev> <scenario> <corpus_dir> <out>`：mkfs → 填语料 → 施加场景 → xfsrecover → `RECOVER/`。
- `audit.py <corpus.manifest> <RECOVER/>`：对比召回，输出矩阵 markdown。

### 局限（诚实记录）

- **mkfs 默认 discard**：loop 镜像上 discard=hole-punch（清零），故 reformat 场景用 `-K`/`nodiscard` 模拟"数据未被 discard"。真实物理盘 TRIM 行为依硬件，召回可能更低。
- **clean rm + clean umount**：正常删除会移除映射并释放块；干净卸载可能使盘上恢复证据减少。普通 XFS 小文件不采用 LOCAL 数据存储，不能把特定测试的零召回推广为所有小文件的原理上限。
- **carve 多块连续**：碎片文件 carve 只取首段连续块 → 可能 PARTIAL 非 FULL。
- **PARTIAL ≠ 可用文件**：G4 段是连续原始字节，含邻接残留/padding，需 `file`/`binwalk`/`strings` 后处理重组；sha256 不匹配（除非单段恰好完整含原文件）。

## 2026-10 内容与畸形输入回归

```bash
sudo apt install xfsprogs attr
meson test -C build --print-errorlogs
sudo python3 testfw/audit-content.py build/db/xfsrecover
SIZE_MB=2048 bash testfw/local-run.sh M0 M1 M2 M3 M4 M5 M6 M7 M8
meson setup build-asan -Db_sanitize=address,undefined -Db_lundef=false -Doptimization=1
meson compile -C build-asan
UBSAN_OPTIONS=halt_on_error=1 meson test -C build-asan --print-errorlogs
```

`audit-content.py` 仅创建自有临时 loop 镜像，不接受已有设备。验证非 2 次幂 AG、NREXT64、稀疏/空/unwritten 文件、RMAP 稀疏重建、深层目录链接、源设备只读、坏 SB、checkpoint 重启；内容逐文件比较 SHA256。发生断言失败时保留镜像和输出，但卸载并解除 loop。

单元测试覆盖编码块地址、短尾 AG、RT 块单位、缺失 RT 设备、短读/配额、fork/xattr 边界、输出软/硬链接、journal 事务提交与分片、generation、绕回/扩展头和 CRC。`M9/tc_inj_multilevel_bmbt_c1.sh` 验证 8192 extent 的三层 BMBT 和 64 MiB 稀疏文件哈希，并在清除盘上 inode 核心后强制核验 C4 DEXT/DBROOT 候选哈希。

M0–M8 的历史用例多数验证行为或标记，不等于逐字节内容正确。`local-run.sh` 将各设备档位映射到同一个小镜像，因此其 PASS 不能证明 TB 级容量适配。用例集没有覆盖所有 XFS 新特性或真实断电时序。

## 同镜像旧新版配对对比

`compare_versions.py` 在 Linux 上新建私有 loop 文件镜像，冻结后给各版本使用独立副本。原件留在镜像外，逐文件比较 SHA-256，并区分独立完整文件、嵌在更大输出中的完整字节、部分内容和未命中。它不接受已有块设备。需要 root、Python 3.10+、xfsprogs、mount/losetup 和 GNU cp；需准备足够磁盘空间保存镜像与候选。

先将三个固定提交分别导出并用同一构建配置编译，然后运行（替换二进制绝对路径；工作目录必须专用于本次测试）：

```sh
PYTHONDONTWRITEBYTECODE=1 python3 testfw/test_compare_versions.py
sudo python3 testfw/compare_versions.py --work /var/tmp/xfsrecover-ab-new \
  --version github-before:c2d7243:/absolute/github-before/build/db/xfsrecover \
  --version internal-before:67f6b64:/absolute/internal-before/build/db/xfsrecover \
  --version audit-after:e070e9f:/absolute/audit-after/build/db/xfsrecover \
  --seeds 20261027 20261028 --max-output-mib 4096
```

默认运行 8 个场景，可用 `--scenarios` 选择子集。每个场景保留冻结镜像、原件、fixture.json；每个版本保留输出、run.log、result.json；总表为 results.json。重复相同配置会跳过已有结果，因此更换二进制时必须使用新的工作目录，不能把旧结果当作重跑结果。恢复进程限时和限内存，评分进程不受该限制。

同种子控制载荷而非文件系统 UUID 或分配时序；跨机器重建不保证镜像哈希相同。需要严格复核某次结果时，应使用该次冻结镜像与原件。已完成的三版本配对结果、指标定义与限制见 [2026-10 对比报告](comparison-2026-10.md)。
