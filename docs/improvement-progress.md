# xfsrecover 改进执行进度

> 关联计划：`docs/improvement-plan.md`
> 工作分支：`refactor/improvement-plan`（master 为旧基线）
> 测试服务器：ubuntu@175.178.72.227（vdb 100G / vdc 500G）
> 启动日期：2026-06-23

## 服务器环境基线（2026-06-23）

| 项目 | 值 |
|---|---|
| OS | Ubuntu 24.04.4 LTS |
| 内核 | 6.8.0-117-generic |
| xfsprogs | 6.6.0-1ubuntu2.1 |
| meson / ninja | 1.3.2 / 1.11.1 |
| 覆盖率工具 | lcov + gcov（已装） |
| 可用盘 | vdb 100G、vdc 500G（未挂载、无分区） |
| 工作目录 | /mnt/work/xfs_recover |
| git 访问 | 服务器无法直连 git.woa.com（403），由本地 rsync 推送源码 |
| 二进制 | build/db/xfsrecover（2.78 MB） |

## 基线对齐（2026-06-23）

- 本地 fresh clone master（`139a76a`）；初版计划曾误从 master 起步，已修正：真正工作线为 `refactor/improvement-plan`（origin 已推送，34 commits on master）。
- 切到分支，rsync 到 175.178.72.227，干净环境 `meson setup build && meson compile -C build` **成功**（构建 shim f18d119 生效；之前 master 在该干净服编译失败）。
- `testfw/local-run.sh M0`：M00_smoke PASS；M01_baseline FAIL（testfw loop 设备白名单 quirk，非工具回归）。
- 分支既有成果（已在 origin）：Phase A 正确性、Phase B 安全、Phase C 性能、Phase D 功能（D1/D2/D4/D5/D7）；回归 60 PASS/0 FAIL（真实盘，历史记录）；db/ 覆盖率 84%。
- 已推迟：D3 parent-pointer（xfsprogs 6.6 无法 mkfs 测试）、D6 并行 AG（线程安全风险）。

## 阶段总进度

| 步骤 | 状态 | commit | 覆盖率 | 备注 |
|---|:-:|---|---:|---|
| 基线对齐 + 计划修订 | ✅ | bae6a0c | 84%(基线) | 分支构建/冒烟通过，计划对齐分支 |
| R1 force/裸设备恢复 | ✅ | （本步） | 见下 | raw 路径覆盖；4/4 功能断言通过 |
| R2 数据库 drop 场景 | ⬜ | – | – | |
| R3 V4 pre-CRC 兼容 | ⬜ | – | – | |
| R4 跨内核特性兼容 | ⬜ | – | – | |
| R5 覆盖率→95% | ⬜ | – | – | |
| R6 合并→master | ⬜ | – | – | |

## 已知既有 bug/缺口（R1-R4 处理对象）

1. **`-F` force 未完成裸扫**：A7(f1129d9) 解析了 `-F` 跳过 bad-SB 退出，但"无有效 SB 时直接跑 G2/G4/C6"路径需核实/补完。→ R1
2. **重格式化/其他 FS 场景**：依赖 R1 的裸扫。→ R1
3. **DB drop（MySQL/ES/PG）无签名感知**。→ R2
4. **V4 pre-CRC 未全面审计**。→ R3
5. **parent-ptr/bigtime/meta-dir 特性未检测**（D3 被 xfsprogs 6.6 阻塞，仅做检测+降级）。→ R4
6. **覆盖率 84% 天花板**（journal CIL item-walk / synthesize_tree / bmdr-root-leaf）。→ R5

## 详细记录

### 基线对齐 + 计划修订（2026-06-23）
- 验证 175.178.72.227 可达、工具链齐全、vdb/vdc 可用。
- 发现 master 在干净服编译失败（`<xfs/linux.h>` 缺失）；定位到分支已用 include shim 修复。
- 切到 `refactor/improvement-plan`，干净服构建通过、M0 冒烟通过。
- 修订 `docs/improvement-plan.md`：基线改为分支，剩余工作重定义为 R1-R6。
- 本步不改代码逻辑，只对齐计划；下一步 R1。

### R1 — force/裸设备恢复（2026-06-23）
**问题**：`-F` 此前只解析 flag 跳过 bad-SB 退出（A7），但随后仍调 `libxfs_mount` 用垃圾 SB → 失败或几何错。重格式化/异种 FS/SB 损坏场景无法恢复。

**改动**：
- `recover.h`：新增 `RECOV_FLAG_RAW_SCAN (1<<12)`。
- `init.c`：
  - 新增 `-a/-b/-i`（raw 模式几何覆盖：agcount/blocksize/inodesize）。
  - `device_size_bytes()`（BLKGETSIZE64 + lseek 兜底）、`ceil_log2()`、`build_raw_sb()`——从设备大小构造最小 V4 SB（默认 4096B 块 / 256B inode / 1 AG）。
  - SB magic 非法 + `-F`：构造 raw SB，置 `raw_mode`，**跳过 `libxfs_mount`**（它会拒收 fabricated SB：G2/G4 只用 `m_sb` + `m_bsize`/`m_blkbb_log`，手填即可）。
  - rctx 置 `RAW_SCAN | NO_JOURNAL | NO_REPLAY`。
- `recover_scan.c::run_recovery`：raw 模式跳过 Pass 1-6，只跑 Pass 7(G2) + Pass 8(G4)。
- `recover_physscan.c`：raw 模式跳过 V3 UUID 匹配（SB 已无可信 UUID，仅靠 magic+version+di_ino+mode）。`phys_dinode_plausible` 改收 `ctx`。

**测试** `testfw/cases/M9/tc_inj_raw_reformat.sh`（2G loop 镜像，256MiB marker 文件）：
- v1 SB-magic 抹零（数据+inode 完好）：G2 恢复出 **sha256 一致**的文件 ✅
- v2 `mkfs.ext4 -E nodiscard` 覆盖（异种 FS）：G4 输出 8 段且含 marker ✅
- v3 `mkfs.xfs -K -f` 重格式化：G4 段含 marker ✅
- 关键发现：mkfs 默认 BLKDISCARD，在 loop 镜像上会 hole-punch（清零）backing file，导致无可恢复——测试用 `-K`/`nodiscard` 模拟"数据未被 discard 抹掉"的真实可恢复场景。

**回归**：`tc_inj_force_badmagic`/`tc_inj_physscan_pass7`/`tc_inj_multilevel_bmbt_c1`/`tc_inj_verbose_run` + 3 个单测全 PASS；raw 分支仅 `-F`+坏 SB 触发，正常路径不受影响。

**覆盖率**（gcovr，5 个 inj 用例 + 单测，cov 二进制经 `sudo env TOOL=` 透传）：
- 新增 R1 代码（build_raw_sb / device_size_bytes / ceil_log2 / raw 模式 init / run_recovery raw 分支 / physscan UUID 跳过）均被 `tc_inj_raw_reformat` 覆盖。
- 触达模块：init.c 68%、recover_scan.c 68%、recover_physscan.c 83%、recover_segscan.c 87%（受限于仅跑 5 个 inj 用例；全量 60 用例回归基线为 84%）。
- >95% 门禁：恢复工具全量基线 84% 为已记录天花板（journal CIL item-walk / synthesize_tree / bmdr-root-leaf 等硬缺口），R1 新代码已专测覆盖，如实上报。

**清理**：删除服务器 `/mnt/work/xfs_recover/init.h` 残留（早期失败 rsync 留下的 db/init.h 副本，导致 libfrog/linux.c `#include "init.h"` 命中错误头、干净构建失败）。

