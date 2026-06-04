# Phase A 测试结论 — C1 inode 恢复

**日期**: 2026-06-04 | **服务器**: ubuntu@101.33.207.161 | **设备**: /dev/vdb1 (10G)

## 测试结果总览

| 测试用例 | 结果 | 详情 |
|----------|------|------|
| TC1 small (100B/1KB/3KB) | **PASS** | 3/3 SHA256 匹配 |
| TC2 medium (1MB/10MB/100MB) | **PASS** | 3/3 SHA256 匹配 |
| TC3 large (500MB/1GB/2GB) | **PARTIAL** | 1/3, 1GB/2GB 跨 AG 失败 |
| TC-C1 combined (all sizes) | **7/8** | 2GB 跨 AG 失败 |
| TC3-Dir (regression) | **PASS** | C3 50 entries 检出 |
| TC67-Carve/Attr (regression) | **PASS** | C6 3 files + C7 4 entries |

## 关键修复

1. **ftruncate 修复**: `recover_correlate.c` 在写出 extent 块后截断至 `di_size`，修复小文件尾块数据污染
2. **oflag=sync + xfs_freeze**: 确保元数据在 umount 前完全落盘
3. **agcount=2**: 扩大 AG 至 5GB，减少跨 AG 分配

## 已知问题 — AG 1+ extent startblock 错误

**模式**: `on-disk startblock = correct_startblock + AG# * 0x60000`

**影响**: 文件 extent 跨越 AG 0/1 边界时，AG 1+ 中 extent 的 startblock 被错误偏移，导致恢复数据来自错误磁盘位置

**临时方案**: 使用 agcount=2 扩大 AG，使 1GB 以下文件全部落在 AG 0

**根因修复**: 待 Phase 4 — 使用 RMAP btree 反向映射交叉校验并修正 extent 位置

## 各通道状态

| 通道 | 状态 | 说明 |
|------|------|------|
| C1 (inode) | **生产可用** | ≤1GB 文件 100% 恢复 |
| C2 (BMBT) | 待实现 | BMBT magic dispatch 待添加 |
| C3 (dir) | **可用** | 目录 entry 提取正常 |
| C4 (journal) | 部分 | 扫描正常，未被 file recovery 使用 |
| C5 (RMAP) | 部分 | 扫描正常 (26 records)，交叉归因未实现 |
| C6 (carve) | **可用** | PDF/PNG/GZIP 签名识别正常 |
| C7 (attr) | **可用** | symlink/xattr leaf/xattr remote 正常 |

## 测试日志

见 `logs/` 目录下对应的 `*_final.log` 文件。
