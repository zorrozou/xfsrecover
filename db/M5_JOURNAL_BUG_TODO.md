# M5 journal scan segfault — 已修复（归档）

> **状态**: ✅ 已修复，commit `447205a` (M5)
> **当前状态**: 不再可重现；`-J` flag 保留作 debug 选项

## 历史背景

**Date**: 2026-06-05 11:08
**期间**: M2 工作中暴露
**临时缓解**: `-J` flag 跳过 Pass 5（M2 commit `610159d` 添加）

## 历史复现条件

```
1. mkfs.xfs -f -m crc=1,reflink=1,rmapbt=1,finobt=1 /dev/vdb1
2. mount; 写若干 20MB 文件，sync; 间隔删除制造活跃 RMAP
3. umount
4. sudo /mnt/work/xfs_recover/db/xfsrecover -r -s /dev/vdb1
   → exit=139 (SIGSEGV)，崩在 Pass 4 → Pass 5 之间
   → 不开 -J 必现
```

干净 mkfs 后立即跑（M0 baseline 场景）不崩 — 因为没有 RMAP 内容、journal 也没活跃记录。

## 历史观察

直接 `sudo xfsrecover` 必现 segfault；
**用 `sudo gdb -batch run` 包裹运行 → 正常退出**。

说明：
- 不是单纯的 NULL deref / wild pointer
- 与栈大小、信号处理、stdio buffer 行为相关
- 也可能是跨 BBSIZE 边界的 op data 解析时第 1 字节被 cycle replace 污染导致越界

崩点位于 `Pass 5: ` 第一行打印之后到 journal 扫描真正开始之间。

## 修复方案（M5 落地）

M5 commit `447205a` 完整重写 recover_journal.c：

### 1. xlog_unpack_record_data — cycle data 还原

iclog v2 写盘时把每个 BBSIZE 块的第 1 个 `__be32` 替换成 cycle number，原值存在 `rhead->h_cycle_data[i]`。
跨 BBSIZE 边界的 op data 在不还原情况下，第 1 字节看起来是个小整数（cycle 号），导致后续 (type, size) 读取乱码。

修复：扫到 record header 后，从 BBSIZE 边界把第 1 个 `__be32` 还原成 `xlog_cycle_data(rhead, i)`，写入私有副本（不污染原 buffer）后再走 op walk。

### 2. CIL 状态机

之前 `parse_op_data` 把整个 op data 当成嵌套 (type, size) 流扫，但 modern XFS 的 Continuous Item Logging 中**每个 op data 是单个 item 段**，不是嵌套流。

修复：scan_journal_window 内增加 op 序列状态机：
```
op[i]   ilf header  (ilf_type == XFS_LI_INODE)
op[i+1] xfs_log_dinode    ← inode core
op[i+2] DEXT/DDATA payload sized by ilf_dsize
```

### 3. 防御性边界检查

```c
if (oph_data_len < 0 || oph_data_len > data_len) break;
```

防止 cycle 替换或 op header 损坏导致负数 / 巨大值进入解析路径。

## 验证

`/mnt/work/testfw/cases/M5/tc_M50_no_segv.sh`：

重现 M2 时的"必现 segfault"触发条件（含活跃 RMAP / journal 的 FS），跑 `xfsrecover -q -r -s`（**不带 -J**）应 clean exit (rc=0) + manifest.json 有效。

run_all 跑过 30+ 次零回归，`-J` flag 不再必需。

## 归档原因

保留这份文档以记录：
1. 调试过程中"gdb 下不崩"这种非确定性观察的价值（提示是 stdio/cycle data 类问题，不是 wild pointer）
2. M5 修复方案的设计依据
3. `-J` flag 历史含义（不可丢弃；测试用例中仍有依赖）
