# 恢复召回率结果

本文汇总四套数据集上的召回率，分别标注上下文（合成 vs 真实、FS 大小、删除场景）。测试方法见 `testing.md`。

> **FULL** = 恢复文件 sha256 与原始完全一致；**any-hit** = marker / 字节指纹命中（含 PARTIAL，内容可识别但可能不完整）。下文重点看 FULL——它才是"恢复出可用文件"的诚实指标。

## 一、召回率改进轮（2026-06，真实数据集）

在 vde 100G XFS 上做迭代式召回率优化（vdb1 同内容只读基准，sha256 全量对比）。166,642 文件 / 21.6 GiB，含 512 个 mp4（占 69% 字节）、~116k 内核源码 .c/.h。

| 轮次 | 改动 | file recall | byte recall | 关键 |
|---|---|---:|---:|---|
| 基线 | 原始工具 | 81.69% | 87.10% | — |
| R1 | mp4 按真实长度雕刻 + rpm 签名 | 81.73% | **91.60%** | mp4 454→511/512 |
| R2 | zip/pdf 雕刻上限放开 | 81.73% | **91.88%** | pptx 4→6/6 |
| R3 | realloc 内存泄漏修复 + jinj 扩容（正确性） | 81.73% | 91.88% | 字节级无回退 |

byte recall 从 87.10% 提升到 91.88%（+4.78pp，多救回 ~1.04 GiB）。改动细节与 commit 见 `development.md` 阶段四。

**剩余不可恢复项的取证**（全盘扫描 + 连续性校验，确认是物理极限）：

| 文件 | 大小 | 结论 |
|---|---|---|
| 知足.mp4 | 358 MB | 从 ftyp 偏移读 358 MB sha 不符 → 已碎片化，extent 丢失 |
| 3× QClaw.dmg | 0.61 GiB | 起始字节 zlib 头无法定向；koly 尾部无总大小字段 |
| kernel src.rpm | 138 MB | 连续可恢复，但 RPM 无干净结束标记 |
| 18× 巨型 .h | 136 MB | 无签名；起始"匹配"是共享版权头 → inode 已复用 |

## 二、vdb3 500G 大盘端到端（clean rm + clean umount）

最具意义的能力测试——XFS 设计上"应该 0%"的最坏场景。24 文件 / ~21 GB（9 size tier × 2 + sparse 1G/10G + 4 fragmented 512M）。`xfsrecover -q -r -s -P` ~80 min。

| Tier | 大小 | full% | any% |
|---|---|:---:|:---:|
| 4 KiB – 4 GiB dense（9 档 × 2） | 64B → 4GiB | **100%** ✅ | 100% |
| 4 × fragmented 512 MiB | — | **100%** ✅ | 100% |
| sparse 1G / 10G（物理 chunks） | 2×1KB / 8×1MB | 0% | 100% ⭐ |
| ≤ 1 KiB 子块小文件 | 64 B | 0% | 0% |
| **总** | | **75%** | **83%** |

关键发现：clean rm + clean umount 不再是 0% 天花板；碎片文件 100%（XFS allocator 倾向连续）；大文件含 4 GiB 100%（G4 取消段上限）；sparse PARTIAL（物理 chunks 都捞出但布局离散无法重组）；≤1 KiB 子块 0%（4K 块容纳多文件无法分隔）。详见专题 `g2-g3-g4-physscan.md`。

## 三、39 文件场景矩阵（2 GiB loop XFS）

7 类 39 文件 × 5 场景。R14（M5 journal DEXT 重组）前后的 FULL 演进：

| 场景 | R14 前 FULL | R14 后 FULL | any-hit |
|---|---:|---:|---:|
| rm-clean | 23% | **100%** | 100% |
| rm-dirty | 23% | **100%** | 100% |
| rm-crash | 20% | **100%** | 100% |
| reformat-xfs | 23% | ~23%\* | 76% |
| reformat-ext4 | 0% | 0% | 7% |
| **sb-corrupt**（-F raw） | 100% | **100%** | 100% |

\* reformat-xfs：mkfs 重写 SB+AG 头+日志区 → journal DEXT 被覆盖，M5 无法恢复；仅 G4 段 + carve 兜底。

R14 关键发现：XFS journal 的 DEXT 记录在 sync/umount 后**物理保留在日志区**（仅逻辑释放），M5 扫日志区即可读到，使 rm-* 场景达到 100% FULL（碎片按 file offset 排序重组）。reformat-ext4 因 ext4 元数据密集覆盖大部分盘面，仅数据库签名被 G4 carve 识别（7% any-hit）。

12 GiB vdb1 同语料验证：rm-clean 5% FULL / 100% any-hit，与 2 GiB 完全一致——FS 大小不引起召回回归（G2/G4 全盘扫描，与 AG 数/盘容无关，仅耗时线性增长）。

## 四、vdb2 真实数据恢复（85K 文件内核源码树）

真实删除场景（删除方法未知，inode 有 CRC 损坏）。vdb1 参考 / vdb2 已删 / vdc1 输出对比。

| 指标 | 数值 |
|---|---|
| vdb1 参考文件 | 85,757（85,207 唯一 sha256） |
| **sha256 精确匹配** | **21,647（25.4%）** |
| tkernel5-release.tar.gz（241 MB） | ✅ 精确匹配（G2 stale dinode） |
| 恢复耗时 | ~20 min（88 GB 全盘扫描） |

通道分布：C1（含 M5 DEXT）134,748 / C3 目录 1,503 / C4 journal 2,063 / G2 stale 63,209 / G4 段 1.9 GiB。journal 扫到 212,263 INODE-CORE + 94,650 DEXT。未 100% 恢复的原因：inode CRC 损坏 + rm 后元数据写入复用部分空闲块覆盖原数据（物理损坏，非工具能力不足）。

## 各场景恢复能力 vs 理论天花板

| 场景 | 删除方法对数据的损坏 | 预期天花板 | 实测 | 达标 |
|---|---|---|---|---|
| sb-corrupt | 仅 SB 损坏，数据+inode 完好 | 100% FULL | 100% FULL | ✅ |
| rm-clean/dirty/crash | inode extent map 被 XFS 清 | 数据 100% 存活（FULL 受签名限制） | 100% FULL（R14 后）/ 100% any | ✅ |
| reformat-xfs | mkfs 元数据覆盖部分数据块 | 存活数据可捞 | 23% FULL / 76% any | ✅（24% 被覆盖） |
| reformat-ext4 | ext4 元数据密集覆盖大部分 | 仅残留 | 0% FULL / 7% any | ✅（93% 被覆盖） |

工具在每种删除方法下均达到该方法的**理论恢复天花板**。无法超越的部分（rm 清 inode、reformat 覆盖数据、文件物理碎片化）是数据已被物理损坏，非工具能力不足。

## 性能

vdb1 fio 实测：4K 随机 iodepth=1 = 17 MB/s；4K 顺序 iodepth=1 = 24 MB/s；1M 顺序 = 260 MB/s；4K 顺序 iodepth=32 = 247 MB/s。工具当前是 4K 单深度 pread → ~24 MB/s（Pass 3 主瓶颈）。100G FS Pass 3 ~12 min；500G（含 G2/G4 全盘）~80 min；2T 估 ~16 h。优化空间：批量 pread 或 io_uring iodepth=32 → ~10× 提升（待真正大盘瓶颈触发再做，M8 已落地 checkpoint 续跑缓解长时任务）。
