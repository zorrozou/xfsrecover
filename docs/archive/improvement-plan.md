# xfsrecover 改进计划（修订版）

> **状态**: 📌 基线已确认，剩余工作逐步执行
> **创建日期**: 2026-06-23（修订：同日，对齐已有分支工作）
> **测试服务器**: ubuntu@175.178.72.227（Ubuntu 24.04 / kernel 6.8 / xfsprogs 6.6），可用盘 `vdb`(100G) + `vdc`(500G)
> **执行进度**: 见 `docs/improvement-progress.md`
> **远端**: https://git.woa.com/zorrozou/xfs_recover.git

## 0. 基线对齐（重要）

工作线为分支 **`refactor/improvement-plan`**（已推送到 origin，34 commits on top of master `139a76a`）。master 是旧基线，不要从 master 重新开始。

分支已完成（见 `docs/improvement-progress.md` 详记与各 commit）：
- **构建自包含**：`include/xfs/{linux,xfs_fs,xfs_types}.h` shim（f18d119）——干净服务器（无 xfslibs-dev）`meson compile` 通过（2026-06-23 在 175.178.72.227 验证）。
- **Phase A 正确性**：A1 inode nextents 偏移、A2 btree PTR_ADDR 用 maxrecs、A3 btree 读长度（child+root）、bmdr root 指针、A4 dir 死循环、A5 segscan 短读死循环、A6 DEL_LOW、A7 解析 `-F`。
- **Phase B 安全**：B1 命令注入→mkdir(2)、B2 btree 指针校验、B3a/B3b btree 加固、B4 claim owner/unclaim、B5 输出配额 `-M`、B6 V5 CRC 校验、B7 write 返回值、B8 JSON 转义。
- **Phase C 性能**：C1 Pass3 批量 pread、C2 disk_lsn 哈希表、C4 fadvise。
- **Phase D 功能**：D1 稀疏重组、D2 子块、D4 realtime（`-T`）、D5 rmap 一致性、D7 细粒度 checkpoint。
- **测试**：corruption-injection 框架；回归 60 PASS/0 FAIL（M0-M9+M11，真实盘）；db/ 覆盖率 84%（实测天花板，详见进度文档）。

已确认的边界：D3 parent-pointer 被 xfsprogs 6.6 阻塞（无法 mkfs 测试）；D6 并行 AG 推迟（线程安全风险）。

## 1. 本轮目标（用户 2026-06-23 指令）

在分支基线上，针对用户明确点名的场景补齐：
1. **文件系统损坏 / 被重新格式化 / 被格式化成其他 FS**：`-F` force 裸设备恢复（A7 只解析了 flag，需补完"无有效 SB 时跳过结构化 Pass、直接跑 G2/G4/C6"的裸扫路径）。
2. **数据库运行中 drop**（MySQL InnoDB、Elasticsearch Lucene、PostgreSQL）：C6 加数据库签名感知。
3. **跨内核版本 XFS 兼容**：V4 pre-CRC 审计；SB 特性标志（parent-ptr/bigtime/needextszgen/metadata-dir）检测+降级。
4. 每步：服务器单元+回归+完整功能测试，覆盖率 > 95%（对恢复工具仍激进，按模块实测，如实上报），单步 commit + push 到分支。

## 2. 剩余工作拆分（R1–R6）

### R1 — force/裸设备恢复模式（重格式化 & SB 损坏）
- 审计 A7 的 `-F` 现状：是否在 SB magic 非法时真正进入裸扫。
- 补完：SB 无效时构造最小 mount（或全 0/默认几何），跳过 Pass 1-6，直接 Pass 7(G2) + Pass 8(G4) + C6 签名雕刻整盘。
- 加 `-a/-b/-i` 几何覆盖参数（推断失败时手填）。
- 场景测试：vdc 上 mkfs.xfs+写数据→`mkfs.ext4` 覆盖→`xfsrecover -F` 验证 G4 捞连续段；mkfs.xfs 重格式化→验证 G2 残留 dinode。
- 回归 + 覆盖率。

### R2 — 数据库运行中 drop 场景
- C6 签名扩展：InnoDB `.ibd`（fil_page）、MyISAM、ES Lucene（`.cfs/.cfe/.si/.liv`）、PostgreSQL 堆页。多块跟踪 + 终止符。
- 场景测试：vdc 起 MySQL 写大表→`DROP TABLE`（不停 mysqld）→`xfsrecover -F -r -s`→audit 召回率；ES 同理。
- 回归 + 覆盖率。

### R3 — V4 pre-CRC 兼容性审计
- 全通道 V4：dinode verify（无 CRC/UUID）、BMBT `XFS_BMAP_MAGIC`、dir2 非 CRC、attr leaf V4、AGFL V4、symlink remote V4。
- 测试：`mkfs.xfs -m crc=0` vdb 跑全套 + V4 专用用例。
- 回归 + 覆盖率。

### R4 — 跨内核特性兼容
- 启动探测 SB feature flags；不支持特性降级 + 告警，不崩溃。
- parent-ptr：能读则用，不能则跳过（xfsprogs 6.6 无法构造测试 → 仅检测+降级路径，加 xfs_db 改 flag 模拟）。
- bigtime / needextszgen / metadata-dir 检测。
- 回归 + 覆盖率。

### R5 — 覆盖率推向 95%
- 针对 R1-R4 新代码补单测；对历史天花板（journal CIL item-walk、synthesize_tree、bmdr-root-leaf）评估是否可破。
- 如实上报每模块覆盖率；95% 作目标，不造假。

### R6 — 合并到 master
- 分支回归全绿后，fast-forward / 合并 `refactor/improvement-plan` → `master`，push（用户已授权）。

## 3. 工作流

- 本地（macOS）改码 + git commit + push 到 `refactor/improvement-plan`。
- rsync 源码到 175.178.72.227 `/mnt/work/xfs_recover/`。
- 服务器：`meson setup build -Db_coverage=true && meson compile -C build` → `meson test` + `testfw/run_all.sh`（真实盘 vdb/vdc）+ 场景测试 → lcov/gcovr 覆盖率。
- 每步更新 `docs/improvement-progress.md`（中文）：改了什么、测试结果、覆盖率、commit sha。
- 单步确认后 push。
