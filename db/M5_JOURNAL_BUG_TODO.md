# M5 待修：journal scan segfault 调研记录

**Date**: 2026-06-05 11:08
**期间**: M2 工作中暴露
**临时缓解**: `-J` flag 跳过 Pass 5（M2 commit `610159d` 添加）

## 复现条件

```
1. mkfs.xfs -f -m crc=1,reflink=1,rmapbt=1,finobt=1 /dev/vdb1
2. mount; 写若干 20MB 文件，sync; 间隔删除制造活跃 RMAP
3. umount
4. sudo /mnt/work/xfs_recover/db/xfsrecover -r -s /dev/vdb1
   → exit=139 (SIGSEGV)，崩在 Pass 4 → Pass 5 之间
   → 不开 -J 必现
```

干净 mkfs 后立即跑（M0 baseline 场景）不崩 — 因为没有 RMAP 内容、journal 也没活跃记录。

## 不确定性观察

直接 `sudo xfsrecover` 必现 segfault；
**用 `sudo gdb -batch run` 包裹运行 → 正常退出**。
说明：
- 不是单纯的 NULL deref / wild pointer
- 可能与栈大小、信号处理、stdio buffer 行为相关
- 也可能是 ssh/tty 的 SIGPIPE 在 fprintf 大量输出时被触发

## 当前迹象

非 gdb 直跑时崩在 `Pass 5: ` 第一行打印之后到 journal 扫描真正开始之间。
`recover_journal.c::recover_journal_scan` 序首：
- 计算 `off_fsb / off_bb / jsize_fsb / jsize_bb`
- 调 `fopen(outpath, "w")` 创建 journal_scan.txt
- 调 `scan_journal_window` → malloc 512MB → pread 整段 journal → 扫描

## M5 修复 checklist

不修字段：
- [ ] 在干净 gdb 包裹 + 直接 sudo 两种环境下分别 run，对比信号、栈、core
- [ ] 检查 fopen / pread 错误返回是否被吞掉（manifest 写入也可能受影响）
- [ ] 检查 buf=malloc(max_scan) 边界是否越界
- [ ] `parse_op_data` 走 bytewise scan 路径时 `offset += p[1] - 1` 的循环是否越界
- [ ] `dump_inode_item` 中 `ilf->ilf_size == sizeof(...)` 比较是否严格（结构体偏移）
- [ ] 重写一遍 cycle data 还原（B4） + DEXT/DBROOT 解码（B3）

## M5 真正的目标

Journal 是干净 rm 场景下能"取删除前 inode core + DEXT 快照"的唯一通道。
M5 完整重写 recover_journal.c 时一并修该段，不需要在 M3/M4 阶段花时间补丁。

## 与 M3/M4 的兼容性

只要继续用 -J 跑，M3/M4 的代码与测试不受影响。
M3/M4 用例都以 `-q -r -s -J` 开头。
