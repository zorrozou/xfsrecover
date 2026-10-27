# M11 已实现：Journal-Aware Inode Field Replay

> 历史设计记录：当前实现仅使用完整提交事务，按 inode generation 分组，选择最近的有效 payload；C4 作为独立候选，不覆盖 C1。参见 [2026-10 审查](audit-2026-10.md)。

> **状态**: ✅ 已实现
> **完成日期**: 2026-06-09
> **Commit**: TBD（本次提交）

## 背景

vdb3 大盘验证发现：盘上 inode 字段 (`u3.bmx[0].startblock`) 与 RMAP 记录的物理位置不一致，工具按 inode 字段读盘 → 内容错。

对照 XFS 内核源码 (`xlog_recover_inode_pass2`)，发现根因：

> **Mount-time kernel 的 journal-replay 行为**：对 journal 中同一 ino 的多条 ILF，按 LSN 顺序回放，最终结果 = **最新 commit 后的状态**。如果 journal 已 commit 但 inode buffer 未刷盘（dirty inode 在 AIL 中等被 push），盘上字段是 **stale**，需要 replay 才能看到正确值。

xfsrecover 之前**直接信任盘上 inode 字段**，没做 replay。

## 修复

### 数据结构

`recover.h`：
- 新增 `RECOV_FLAG_NO_REPLAY` 标志位（默认 OFF，即默认开启 replay）
- `recovered_inode_t` 增加 `di_lsn` 和 `from_journal` 字段
- `recovery_context_t` 增加 `disk_lsn[]` 表，记录每个 alive inode 的 on-disk `di_lsn`

### Pass 2 (recover_inode.c)

每处理一个 V3 inode（无论 alive/deleted），调用 `recover_disk_lsn_record(ctx, ino, di_lsn)`，把盘上 `di_lsn` 加入跟踪表。

### Pass 5 (recover_journal.c)

把 earliest-wins dedup 改为 **per-ino 桶 + 末尾统一解析**：

- `journal_inject_inode()`: 把每条 journal ILF+CORE+DEXT/DDATA 的 snapshot 放入 `jinj_buckets[ino]`，最多 8 个/ino
- `journal_resolve_snapshots()`: 在所有窗口扫描结束后调用：
  - 查 disk_lsn[ino]
  - 如有 disk_lsn 且 replay 开启：找 latest-LSN-with-payload，若 LSN > disk_lsn → 走 `recover_replace_inode`（覆盖 Pass 2 的 stale 输出）
  - 如无 disk_lsn 或 latest 未超过 disk：走原 earliest-wins 路径（保持 M5 删除恢复行为）
  - 如 has_disk && 没找到 replay-级别 snapshot → 不输出（避免重复）

### recover_correlate.c

新增：
- `recover_disk_lsn_record/lookup`: disk-LSN 表的 add/get
- `recover_replace_inode`: 删 manifest 中已有的 C1 entry 后重新 output

### CLI (init.c)

新增 `-R` flag：跳过 journal replay，强制使用盘上 stale 字段（debug/对比用）。

## 验证

### 测试用例：`testfw/cases/M11/tc_M11_journal_replay.sh`

四项断言全部 PASS：

| # | 验证内容 | 结果 |
|---|---|---|
| 1 | alive 文件 sha256 一致（无回归） | ✅ PASS |
| 2 | 删除文件经 M5 journal DEXT 恢复（M5 路径未受影响） | ✅ PASS |
| 3 | `-R` 标志正确禁用 replay | ✅ PASS |
| 4 | journal_scan.txt 抓到 INODE-CORE 的 LSN（M11 plumbing 工作） | ✅ PASS |

### 全量回归

run_all 28/28 PASS, 0 regression（commit 时间：2026-06-09）。

## 影响

### 真实生产场景

M11 在以下情况下能提供正确恢复：

- **crash 后恢复**：journal 已 commit 但 inode buffer 未刷盘。最常见的真实场景。
- **freeze + 异常 unmount**：与 vdb3 类似的 dirty-FS 状态。

### vdb3 复测预期

vdb3 那种盘上 startblock 错（指向偏移 6GB 处的随机数据）的情况，如果 journal 中还有正确的 ILF/INODE-CORE 条目，M11 默认会用 journal 版本覆盖。如果 journal 已 checkpoint 出去（vdb3 测试中 `xfs_freeze` + 长时间 cleanup 会刷出去），M11 也无能为力——这种状态下需要 M10 RMAP 交叉校验兜底。

### 性能

- 每个 V3 inode 多一次 `disk_lsn[]` 数组追加（O(1) amortized）
- Pass 5 末尾的 resolve 是 O(N_buckets × N_snapshots_per_bucket) ≈ O(N) 总
- 查 disk_lsn 是 O(N_disk) 线性扫描，N_disk ≤ inodes_total
- 无 N² 风险

## 已知边界 case

- **iclog v1 / V4 FS**：不存 di_lsn，`disk_lsn = 0`，journal 的任何 LSN > 0 → 总是 replay。M11 在 V4 fs 上行为更激进（这是合理的，因为 V4 没有 LSN 一致性保证）。
- **journal 已绕圈覆盖**：journal 没有该 ino 的条目，无法 replay。这种情况退化到现有 Pass 6 G1 RMAP→BMBT 路径（M9）。
- **CIL 中 LSN=0 (未 stamp)**：journal 中 INODE-CORE 的 di_lsn 字段在某些写路径下可能是 0。`if (s->di_lsn > disk_lsn)` 会拒绝，退到 earliest-wins fallback，行为与 M5 一致。

## 未来扩展

- M10 (RMAP 一致性交叉校验): 当 journal 也无法 cover 时的兜底
- 量化 vdb3 重测：M11 + M10 联合后 B-mid / C-big / D-reflink 召回率应有显著提升

## 相关代码

- `db/recover.h` — 类型与 API 声明
- `db/recover_inode.c::recover_inode_process` — Pass 2 LSN 记录
- `db/recover_journal.c::journal_resolve_snapshots` — Pass 5 末尾解析
- `db/recover_correlate.c::recover_disk_lsn_*` / `recover_replace_inode` — 辅助 API
- `db/init.c` — `-R` CLI flag
- `testfw/cases/M11/tc_M11_journal_replay.sh` — 单元测试
