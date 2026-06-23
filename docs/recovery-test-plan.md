# XFS 数据恢复综合测试方案

> **目标**：系统验证 xfsrecover 在不同 FS 大小、文件大小、文件类型下，对误删除 / 重格式化 / 文件系统损坏等场景的恢复效果。
> **测试服务器**：ubuntu@175.178.72.227（vdb 100G / vdc 500G / loop 镜像）。
> **执行**：`testfw/recovery_matrix/` 下的语料生成器 + 矩阵驱动器 + 审计器。

## 1. 测试矩阵

三维交叉（为控制总时长，取代表性子集，详见 §5）：

### 1.1 文件系统大小
| 档 | 大小 | 设备 | 用途 |
|---|---|---|---|
| S | 2 GiB | loop 镜像 | 全场景矩阵（快，每轮 ~2 min） |
| M | 50 GiB | /dev/vdb | 大盘单场景验证（~15 min/轮） |
| L | 500 GiB | /dev/vdc | 终极大盘抽检（按需） |

### 1.2 场景（数据丢失方式）
| 代号 | 场景 | 构造 | 期望主恢复路径 |
|---|---|---|---|
| rm-clean | 误删除 + 干净 umount | rm 文件 → sync → umount | C1（freed inode 残留 extent）/ M5 journal / G4 |
| rm-dirty | 误删除 + 异常停机 | rm → xfs_io shutdown -f → umount -l | M5 journal DEXT / C1 / G4 |
| reformat-xfs | 被 mkfs.xfs 重新格式化 | mkfs.xfs -K -f（不清零数据） | G2 残留 dinode / G4 连续段 |
| reformat-ext4 | 被格式化成 ext4 | mkfs.ext4 -E nodiscard | G4 连续段（无 XFS 元数据） |
| sb-corrupt | SB 损坏 | dd 抹零 SB magic | -F raw 模式 → G2+G4 |

### 1.3 文件类型语料（~30 种，分 7 类）
| 类 | 类型 | 生成方式 |
|---|---|---|
| 代码 | .py .c .js .go .rs .java .sh .json .xml .yaml .toml .ini | 真实代码片段 |
| 图片 | .png .jpg .gif .bmp .tiff .webp .svg | `convert` 生成 / 下载样本 |
| 视频 | .mp4 .mkv .webm | `ffmpeg` 生成短片段 |
| 压缩 | .zip .tar.gz .7z .gz .xz .bz2 | 打包语料子集 |
| 数据库 | .ibd(InnoDB) .db(SQLite) .cfs(Lucene) PG heap | mariadb / sqlite3 / 构造 |
| 配置 | .conf .cfg .env .properties | 真实配置文本 |
| 文档 | .pdf .txt .html .csv | 构造 / 下载 |

每个文件带唯一 marker（文件名+类型+序号嵌入内容），便于恢复后 grep 部分命中。

### 1.4 文件大小档
| 档 | 大小 | 代表类型 |
|---|---|---|
| tiny | < 4 KiB | 代码/配置（LOCAL 格式） |
| small | 4 KiB – 1 MiB | 代码/配置/小图（EXTENTS 1 段） |
| medium | 1 – 50 MiB | 图片/压缩/数据库（多段） |
| large | 50 MiB – 1 GiB | 视频/大数据库（BMBT） |

## 2. 审计方法

每个语料文件记录 `原始 sha256` + `marker 字符串`。恢复后：
- **FULL（sha256 一致）**：在 `RECOVER/files/` 中找到 sha256 完全匹配的文件 → 元数据路径（C1/M5/G2）精确恢复。
- **PARTIAL（marker 命中）**：在 `RECOVER/files/`（carve）或 `RECOVER/raw/`（G4 段）中 grep 到 marker → 物理兜底恢复（内容可识别但可能不完整/含邻接数据）。
- **MISS**：都未命中。

输出召回矩阵：行=文件类型，列=场景，单元格=`FULL%/any%(PARTIAL)`。

## 3. 执行脚本

- `gen_corpus.sh <dir>`：生成全部语料到目录，输出 `corpus.manifest`（文件名/类型/大小/sha256/marker）。
- `run_matrix.sh <dev> <scenario> <corpus_dir> <out>`：在设备上 mkfs→填语料→施加场景→`xfsrecover`→产出 `RECOVER/`。
- `audit.py <corpus.manifest> <RECOVER/>`：对比召回，输出矩阵 markdown。

## 4. 验收

- **rm-clean**：XFS 设计上 inode extent map 残留 → C1 应高 FULL 召回（小文件 LOCAL 除外，依赖 journal/G4）。
- **rm-dirty**：journal 未 checkpoint → M5 DEXT 应高 FULL 召回。
- **reformat-xfs**：数据段残留 → G4 high any% 召回；G2 可能捞残留 dinode。
- **reformat-ext4**：无 XFS 元数据 → 仅 G4 any% 召回（FULL 极低，块可能被 ext4 元数据覆盖）。
- **sb-corrupt**：-F raw 模式 → G2+G4 召回（数据完好则 FULL 高）。

## 5. 实际执行子集（控制时长）

- **主矩阵**：S(2G) × 5 场景 × 全语料（~30 文件）。每场景 ~2 min + 审计 → 全矩阵 ~20 min。
- **大盘验证**：M(50G vdb) × rm-clean × 全语料（~15 min）→ 验证 FS 大小对召回无回归。
- **大文件**：large 档（视频/大库）在 S 上跑（避免 50G 时长）。
- （L 500G 按需抽检 1 个场景。）

## 6. 局限与诚实

- **mkfs 默认 discard**：loop 镜像上 discard=hole-punch（清零），故 reformat 场景用 `-K`/`nodiscard`。真实物理盘 discard 行为依硬件，结果可能不同——文档注明。
- **clean rm + clean umount**：XFS `xfs_inode_uninit` 清 inode extent → 小文件 LOCAL/inline 召回为 0 是设计天花板（非 bug），靠 journal/G4 兜底。
- **carve 多块连续**：碎片文件 carve 只取首段连续块 → 可能 PARTIAL 非 FULL。
- 结果如实上报，不造假。
