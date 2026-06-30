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
| R1 force/裸设备恢复 | ✅ | a1dc34a | 见下 | raw 路径覆盖；4/4 功能断言通过 |
| R2 数据库 drop 场景 | ✅ | 3cab5ed | recover_carve.c 90% | 4 DB 签名；4/4 功能断言通过 |
| R3 V4 pre-CRC 兼容 | ✅ | 4adfc73 | recover_dir.c 78% | V4 不崩+无假阳性；ftype 修复 |
| R4 跨内核特性兼容 | ✅ | 367c322 | init.c 70% | 特性检测+未知告警+优雅降级 |
| R5 覆盖率评估+补漏 | ✅ | （本步） | db/ 82.8% | 95% 不现实；诚实补漏+记录硬缺口 |
| R6 合并→master | ✅ | （merge） | db/ 82.8% | refactor/improvement-plan 合入 master |
| R7 inobt 多层递归修复 | ✅ | a792b53 | 见下 | 3+-层 inobt 不再丢 chunk |
| R8 physscan NREXT64 修复 | ✅ | 77b26f0 | 见下 | G2 正确读 NREXT64 inode extent 数 |
| R9 physscan V2 ino 归属 | ✅ | 2802704 | 见下 | G2 对 V4 fs 的 V2 inode 用位置推导 ino |
| R10 DB 运行中 drop 端到端 | ✅ | （本步） | – | 实测 MariaDB DROP TABLE → C1 恢复 .ibd |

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

### R2 — 数据库运行中 drop 场景签名（2026-06-23）
**问题**：C6 carve 只有通用文件签名（PDF/ZIP/SQLite/图片…），无数据库格式感知。MySQL `DROP TABLE` / ES 删除分片 / PG drop 后，.ibd/Lucene/WAL/heap 数据块进入空闲池，G4 兜底能捞原始段但无格式识别与精确多块组装。

**改动**（`db/recover_carve.c`）：
- `file_sig_t` 扩展 `validate()` + `total_blocks()` 回调 + `per_block_terminator` 字段（取代之前按 `sig->name` 字符串分支的写法，更通用）。
- 新增 4 个数据库签名（偏移/魔数均经服务器实测确认）：
  - **lucene**：CODEC_MAGIC `0x3fd76c17` @0（ES/Lucene 所有段文件 .cfs/.cfe/.si/.liv/.fdt…），cap 8192 块。
  - **innodb**：MySQL/InnoDB `.ibd` page0。prefilter `FSP_NOT_USED@42==0`，`innodb_validate` 确认 page0（fil_page_offset@0==0）+ `FSP_SIZE@46` 合理；`innodb_total_blocks` = `FSP_SIZE × 16KB / fs_bsize`（精确长度，可 sha256 匹配）。
  - **pgwal**：PostgreSQL WAL 段。`XLOG_PAGE_MAGIC` 跨大版本变化（PG16=0xD113），但高字节 `0xD1` 稳定 → prefilter byte[1]==0xD1，`pgwal_validate` 查 `xlp_tli@4>0`。
  - **pgheap**：PG heap/main fork 页。`pd_pagesize_version@18 == 0x2004`（LE `04 20`），`pgheap_validate` 查 `pd_lower@14>=24`、`pd_upper@16>pd_lower`、`<=8192`。
- 实测依据：服务器装 mariadb-server + postgresql-16，创建真实表后 xxd 确认——InnoDB t.ibd 65536B=4 页 ↔ FSP_SIZE=4；PG heap pd_pagesize_version=0x2004；PG16 `XLOG_PAGE_MAGIC=0xD113`（查 server dev 头文件 `xlog_internal.h`）。

**测试** `testfw/cases/M9/tc_inj_carve_db.sh`：生成真实 MariaDB .ibd + PG heap + PG WAL + crafted Lucene 文件，拷入 loop XFS → rm → clean umount → `xfsrecover -q -s -P -X`（**不带 -r**：否则 C1 经残留 extent map 抢占块、carve 不触发）→ 断言：
- innodb：carve 出文件 sha256 与原 .ibd 一致（FSP_SIZE 精确长度）✅
- lucene：carve 段含 marker ✅
- pgheap：carve 文件 @18 == 0x2004 ✅
- pgwal：carve 文件 byte[1] == 0xD1 ✅
- 4/4 PASS。

**回归**：`tc_inj_carve_multisig`（PDF/ZIP/SQLite/PNG/GZ）仍 PASS；`tc_inj_attr_crafted`/`tc_inj_verbose_run` PASS。修了 multisig 的 `/tmp/inj_sig.bin` 残留（sticky 目录下 root 属主文件导致下次 ubuntu 写失败）——加 `rm -f` 自清理。

**覆盖率**（gcovr，cov 二进制经 `sudo env TOOL=` 透传）：`recover_carve.c` **90%**（108/120）；4 个 DB validator + 签名表 + dispatch 路径全覆盖；未覆盖为 sqlite 边界 + write/verbose 错误路径。

### R3 — V4 pre-CRC 兼容性审计（2026-06-23）
**审计**：`mkfs.xfs -m crc=0` 建 V4 fs（di_version 1/2 inode、dir2 magic、attr leaf V4、无 rmapbt/reflink、AGFL 无 CRC 头），全通道实测。结论：inode/dir/attr 代码用 libxfs 宏（`XFS_DFORK_PTR`/`XFS_DFORK_SIZE`/`dinode_get_nextents`/`XFS_LITINO`）已正确处理 V1/V2/V3；AGFL/BMBT/dir2/attr-leaf/symlink V4 vs V5 分支齐全。发现两类真 bug：

**Bug 1（R2 回归，pgwal 假阳性）**：`pgwal_validate` 用大端读 `xlp_tli`/`xlp_pageaddr`，但 PostgreSQL WAL 是平台端序（x86 小端）——真实段 tli=1 存为 `01 00 00 00`，被 `be32` 读成 16777216，校验失败；同时仅靠 `byte[1]==0xD1`+`tli>0` 在 V4 残留数据块上产生 4 个假阳性 `carve_*_pgwal`。
- 修复：改小端读 `xlp_tli@4`（限 1..0xFFFF）+ `xlp_pageaddr@8`（限 `%8192==0`，WAL 页必然 8K 对齐）。假阳性清零、真实段检出恢复。

**Bug 2（V4+ftype 目录项大小）**：`recover_dir.c` 按 `v5`(CRC) 选 entsize，但 filetype 字节由 `sb FTYPE` 特性决定、与 CRC 无关。`mkfs.xfs -m crc=0` 默认 `ftype=1` → V4 fs 用 dir2 magic **但**目录项带 filetype 字节，旧逻辑按 v5=0 算小了 entsize，错位解析。`recover_inode.c` sf-dir 解析同病（用 `hascrc` 判 ftype）。
- 修复：两处改用 `xfs_sb_version_hasftype(&mp->m_sb)` 决定 entsize/sf-dir ftype 字节。V5（hascrc=hasftype=1）行为不变。

**测试**：
- `tc_inj_v4_compat.sh`：V4 fs（40 文件目录+symlink+xattr），rm+umount，恢复。断言 rc=0（不崩）+ 0 假阳性 pgwal/pgheap carve。2/2 PASS。
- `tc_inj_v4_dir_ftype.sh`：确定性注入——用 Python 构造 V4 dir2 BLOCK 块（magic 0x58443242 + 2 个 ftype 项 file1/file2），dd 到空闲块 agbno 100，恢复，断言 `C3: dir block ... entries=2`（验证 ftype entsize）。1/1 PASS。
- 关键数据（服务器 `sizeof` 探针）：`xfs_dir2_data_hdr_t`=16，`XFS_DIR2_BLOCK_MAGIC`=0x58443242，`XFS_DIR2_DATA_ALIGN`=8。

**回归**：V5 `tc_inj_carve_multisig`/`tc_inj_attr_crafted`/`tc_inj_carve_db` 仍 PASS（ftype 修复对 V5 无行为变化）。

**覆盖率**：`recover_dir.c` 78%（ftype 分支覆盖）；`recover_inode.c` 33%（受限于这 5 个用例，全量回归覆盖更多）。R3 触达的 ftype 分支均被 v4_dir_ftype 覆盖。




### R4 — 跨内核特性兼容（2026-06-23）
**审计**：vendored libxfs（xfsprogs 6.10）只认 FINOBT/RMAPBT/REFLINK（ro_compat）+ FTYPE/SPINODES/META_UUID（incompat）+ LAZYSBCOUNT/ATTR2/PARENT(features2)。现代 kernel/mkfs 默认启用 NREXT64/INOBTCNT/PROJID32/NEEDSREPAIR/BIGTIME，这些位对 vendored 是"未知"，但工具实测能 mount+恢复（libxfs_mount DEBUGGER 模式宽容）。dinode_get_nextents 已正确按 `di_flags2 & XFS_DIFLAG2_NREXT64` 处理 NREXT64。bigtime 时间戳未被工具解码（仅 atime==0 判定，零即零，无影响）。

**改动**（`init.c`，mount 后、非 raw 模式）：新增特性报告 `recover_report_features`：
- 打印 `version/features2/ro_compat/incompat` 十六进制。
- 硬编码识别现代位（vendored 头缺常量）：NREXT64(features2 0x100)、PROJID32(0x80)、INOBTCNT(ro_compat 0x8)、BIGTIME(0x10)、NEEDSREPAIR(incompat 0x8)。
- 未知位（vendored 已知集 + 现代已知集 之外）→ 告警 "unknown ... bits 0x.. (newer-kernel fs; ...)"，对 incompat 明示 "parsing may be wrong"。
- 仅告警不退出：实测设未知 incompat 位 0x10（模拟 parent-ptr/metadir），工具 rc=0 优雅继续。

**关键发现**：默认 mkfs fs（未挂载）incompat=0xb 含 NEEDSREPAIR(0x8)——mkfs 置位、首次 mount 清除；初版误将其当未知位告警，已识别为 benign。

**测试** `tc_inj_feature_flags.sh`：默认 fs → 特性报告打印 + NREXT64 解码 + 无未知告警；xfs_db 设未知 incompat 0x10 → 告警打印 + rc=0。5/5 PASS。
（bigtime 位在本服务器 mkfs 小 loop 镜像上未被实际置位，ro_compat=0xf 无 0x10；检测代码 `if (ro & 0x10)` 正确，环境所限未触发。）

**回归**：V5 carve_multisig、V4 v4_compat、R1 raw_reformat 仍 PASS。`init.c` 70%。

### R5 — 覆盖率评估 + 可行补漏（2026-06-23）
**方法**：cov 构建（`-Db_coverage=true`）+ `meson test`（3 个单测）+ 全量 36 个 inj 用例（`sudo env TOOL=` 透传 cov 二进制），gcovr 汇总所有 `.gcda`。

**结果**：db/ **82.8%**（2670/3223 行），函数 **93.1%**，分支 **61.4%**。较补漏前 81.5% 提升。
- 高覆盖：recover_util.c 100%、recover_pathutil.c 99%、recover_repair.c 96%、recover_rmap.c 95%、recover_refcount.c 92%、recover_carve.c 90%。
- 中覆盖：recover_inode.c 86%、recover_attr/bmbt/correlate.c 84%、recover_physscan.c 83%、recover_segscan.c 89%。
- 低覆盖（硬缺口）：recover_journal.c 71%、recover_scan.c 73%、recover_dir.c 78%、init.c ~72%。

**补漏**：
- 新增 `tc_inj_cli_r1_flags.sh`：覆盖 R1/D4 的 `-T/-a/-b/-i` 缺参/非法值（rc=2）+ raw 模式 `-F -a 1 -b 4096 -i 256`（rc=0）+ `-T` 不存在 rtdev（rc!=0）。
- 修 `tc_inj_dir_deadloop.sh` 的 `/tmp/inj_dir.bin` sticky 残留（同 multisig 的 rm -f 自清理），恢复运行。
- `meson test` 纳入测量 → recover_util.c 62%→100%、recover_pathutil.c 81%→99%。

**95% 不可达，诚实记录硬缺口**（恢复工具特性，非测试不足）：
1. **recover_journal.c 71%**：`parse_op_data` 的 CIL item-walk 用 `[type][size]` 启发式前缀，真实 XFS log item 不规整匹配；覆盖需手工构造 `xlog_rec_header`+vec 记录（复杂、易错）。`scan_journal_window` 的多窗口/边界分支、`journal_resolve_snapshots` 的 replay 路径需特定 journal 状态。
2. **recover_scan.c 73%**：Pass 1-6 结构化扫描的内部节点/AGFL/multi-AG 分支需特定多级 btree + AGFL 填充 fs；部分错误路径（read fail、level mismatch）仅在损坏场景触发。
3. **recover_dir.c 78%**：V4 dir2 owner=0 路径、unused-entry 边界、大目录 leaf/node 分支需构造特定 dir 块。
4. **init.c ~72%**：各 `-M/-T/-a/-b/-i` 错误退出分支 + 非 raw mount 错误路径，部分需特定坏盘。
5. **recover_correlate.c 84%**：`synthesize_tree` 需 orphaned dir block 解析出 dir_entries 链（rm+umount 不稳定产生）；深错误路径。

**结论**：>95% 对本恢复工具不现实（与既有 84% 天花板记录一致）。R1-R4 新增代码均被对应专测覆盖（raw 路径、DB 签名、V4 ftype、特性检测）。如实上报 82.8%，不造假。

### R6 — 合并到 master（2026-06-23）
- `git checkout master && git merge --no-ff refactor/improvement-plan`。
- 冲突：`docs/improvement-plan.md` 与 `docs/improvement-progress.md`（master 上的旧 S0-S7 版 vs 分支修订版，add/add）→ 取分支版本（`--theirs`）。
- 合并后 master 含全部 R1-R5 改动 + 既有 Phase A-D/G2/G4 工作。回归 36 inj 用例 + 3 单测全 PASS；db/ 覆盖率 82.8%。
- 至此 R1-R6 全部完成：
  - R1 force/裸设备恢复（重格式化 / 异种 FS / SB 损坏）
  - R2 数据库运行中 drop 签名（MySQL InnoDB / ES Lucene / PostgreSQL WAL+heap）
  - R3 V4 pre-CRC 兼容（pgwal 假阳性 + V4+ftype 目录项大小修复）
  - R4 跨内核特性兼容（特性检测 + 未知告警 + 优雅降级）
  - R5 覆盖率评估 + 补漏（db/ 82.8%，诚实记录硬缺口）
  - R6 合并到 master

### R7 — inobt 多层 B+tree 递归修复（2026-06-23，第二轮审计）
**问题**（第一轮 R1 计划遗留）：`recover_scan.c::scan_ag_inodes` 的 inobt 内部节点分支只下降一层，且只处理 `bb_level==0` 的子块（叶子）；若 inobt ≥3 层（大型 fs，单 AG inode 数 > ~8M），中间内部节点的子块是非叶子 → 不递归 → 整棵子树的叶子 chunk 全部丢失，对应 inode 漏扫。`walk_bno_tree` 早已正确递归，二者不一致。

**改动**：
- 抽出 `process_inobt_leaf(ctx, agno, block)`（叶子记录→inode chunk→逐 inode 分类），消除原先 root-leaf / child-leaf 两份重复逻辑。
- 新增 `walk_inobt_block(ctx, agno, block, level)`：level==0 调 `process_inobt_leaf`；否则按 maxrecs 取 ptr 数组，对每个合法子指针递归 `walk_inobt_block(child, child->bb_level)`。带 B3 深度上限（RECOV_BTREE_MAXLEVEL=32）+ B2 指针校验。
- `scan_ag_inodes` 精简为：读 root → `walk_inobt_block(ctx, agno, root, root->bb_level)`，删除原来内联的 if-leaf/else-internal 块及未用变量。

**测试**：
- `tc_inj_multilevel_inobt3.sh`：V4 fs（无 CRC 便于裸块注入），300 文件 → 在现有 inobt 叶子之上注入 2 个内部层（root L2 → internal L1 → leaf L0，AGI root/level=3），断言 `inodes_total >= 300`。PASS（inodes_total=320，证明 3 层全下降；旧代码只降一层 → ~0）。
- 回归：M00_smoke、M12_size_matrix、M32_multilevel_inobt（2 层，inodes_total=60032）、tc_inj_multilevel_bno、tc_inj_multilevel_bmbt_c1 全 PASS（1/2 层不回归）。
- 真 3 层 inobt 需单 AG >8M inode（测试机不现实），故用注入证明；递归模式与已测的 walk_bno_tree 一致。

**关键数据**：V4 xfs_btree_block 短头=16B，inobt internal maxrecs=(4096-16)/8=510，ptr[1] 偏移=16+510*4=2056；XFS_IBT_MAGIC=0x494e4254。

### R8 — G2 physscan NREXT64 extent 计数修复（2026-06-23，第二轮审计）
**问题**：`recover_physscan.c:192` 直接 `be32_to_cpu(dip->di_nextents)` 读 extent 数，未用 A1 引入的 `dinode_get_nextents()`。NREXT64 inode 的 extent 数存在 8 字节 `di_big_nextents` 联合（与 `di_nextents` 同偏移 76），`be32` 只读高 4 字节 → 小文件高 4 字节为 0 → G2 判 nextents=0 → 跳过 extent 遍历 → journal 区残留的 NREXT64 stale inode 漏恢复。A1 已在 C1/分类路径修过同类 bug，G2 漏网。

**改动**：`recover_physscan.c` include `recover_util.h`，`ri->nextents = (int)dinode_get_nextents(dip)`（NREXT64 走 8 字节 `di_big_nextents`，否则 4 字节 `di_nextents`）。

**测试** `tc_inj_physscan_nrext64.sh`：拷贝真实 1-extent V3 inode，patch `di_ino@152` 为伪 ino、`di_flags2@120 |= NREXT64(1<<4)`、写 `di_big_nextents@76`(8B BE)=1（高 4 字节=0，旧 `be32` 读 0），注入空闲块。G2 应恢复 `files/<伪ino>_low.recovered`。PASS（旧代码 nextents=0 跳过 → 不恢复）。
- 偏移实测（`offsetof` 探针）：di_nextents@76、di_flags2@120、di_ino@152、di_uuid@160、sizeof(xfs_dinode)=176。
- 回归：tc_inj_physscan_pass7、tc_inj_physscan_stale 仍 PASS。

### R9 — G2 physscan V2 (V4 fs) inode ino 归属修复（2026-06-23，第二轮审计）
**问题**：`recover_physscan.c` 无条件 `be64_to_cpu(dip->di_ino)` 取 ino，但 V2 inode（V4 fs）没有 `di_ino` 字段（偏移 152 是 data fork）→ 读到垃圾 ino。后果：G2 在 V4 fs 上恢复 V2 stale inode 时 ino 错乱（文件名/manifest 里是垃圾 ino，去重也失效——若垃圾 ino 恰好命中已恢复 inode 则误跳过=漏恢复，或为 0 则直接跳过）。V3/V5 不受影响（di_ino 字段存在）。

**改动**：V3 用 `di_ino`；V2 改用物理字节位置推导 ino：`byteoff = off + pos`（G2 扫描缓冲偏移+槽内偏移）→ `agno = byteoff / (agblocks*bsize)`、`agbno`、`slot` → `XFS_AGINO_TO_INO`。对 chunk 对齐的真 inode 位置推导值=真 ino（去重正确）；对 journal 残留副本（非对齐）是确定性合成 ino（不再随机垃圾，碰撞概率低）。

**测试** `tc_inj_physscan_v2.sh`：V4 fs，拷贝真实 V2 EXTENTS inode 注入空闲块 agbno=25，跑 G2，断言恢复为 `files/<25*inodes_per_block>_low.recovered`（AG0 位置推导 ino=400）。PASS（旧代码读偏移152垃圾）。回归 physscan_pass7/stale/nrext64/v4_compat 仍 PASS。

### R10 — 数据库运行中 DROP TABLE 端到端验证（2026-06-23）
**目标**：实测用户场景"数据库运行中文件被数据库程序 drop"（R2 只测了 cp+rm 的 carve 签名，未跑真实 DB DROP）。

**方法** `tc_inj_db_drop_live.sh`：loop XFS 上 `mariadb-install-db` 初始化 datadir → 启动 mariadbd → 建库建表（InnoDB，2000 行带唯一 marker）→ FLUSH → **DROP TABLE（mariadbd 运行中）** → mysqladmin shutdown → umount → `xfsrecover -q -s -P -X` → grep marker。

**结果**：marker 在 `files/135_medium.recovered` 命中（C1 元数据恢复）。
- 关键发现：MariaDB DROP TABLE unlink .ibd 后，**inode 的 extent map 在磁盘上残留**（di_mode=0 但 di_nextents>0，DEL_MEDIUM 层级）。C1（`-r` 扫 freed 槽位）经残留 extent map 直接读出 .ibd 数据页 → marker 恢复。
- C6 carve=0：C1 先 `recover_claim_extent` 占用 .ibd 数据块（含 FSP_HDR page0），carve 命中已 claimed 块 → 跳过（无重复输出，符合 M6 dedup 设计）。R2 的 InnoDB carve 签名作为**兜底**——当 inode 被彻底清零（crash/dirty 场景 extent map 丢失）时才接管。
- 结论：clean-ish 停库 + umount 的 DB DROP 场景，C1 元数据路径即可恢复（最佳结果，sha 精确）；carve/G4 兜底覆盖 inode 清零的更坏场景。

**注意（测试工程）**：MariaDB 不支持 `generate_series`/CTE-before-INSERT，改用 Python 生成 VALUES；每次跑前必须 `pkill mariadbd` + `losetup -D` 清理残留（失败退出不触发 trap 清理 mariadbd）。
