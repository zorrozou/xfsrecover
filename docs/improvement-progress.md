# xfsrecover 改进执行进度

> 关联计划：`docs/improvement-plan.md`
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
| 可用盘 | vdb 100G、vdc 500G（均未挂载、无分区） |
| 工作目录 | /mnt/work/xfs_recover |
| git 访问 | 服务器无法直连 git.woa.com（403），改由本地 rsync 推送源码 |

## 仓库基线

- master HEAD：`139a76a`（docs: mark R4 complete）
- db/：14 `.c` / 5738 LoC
- testfw：31 个 `tc_*.sh`（29 milestone + Mall + G4）

## 阶段总进度

| 步骤 | 状态 | commit | 覆盖率 | 备注 |
|---|:-:|---|---:|---|
| 审计 + 计划 | ✅ | （本步） | – | 现状审计完成，写出 improvement-plan.md |
| S0 构建自包含 + 覆盖率地基 | ⬜ | – | – | 待执行 |
| S1 inobt 多层递归修复 | ⬜ | – | – | |
| S2 强制/裸设备恢复模式 | ⬜ | – | – | |
| S3 V4 pre-CRC 兼容性 | ⬜ | – | – | |
| S4 数据库 drop 场景增强 | ⬜ | – | – | |
| S5 跨内核特性兼容 | ⬜ | – | – | |
| S6 大盘批量 pread 性能 | ⬜ | – | – | |
| S7 内存与鲁棒性收尾 | ⬜ | – | – | |

## 审计发现清单（待 S0–S7 逐项处理）

1. **构建可移植性 bug**：`meson.build` 未生成统一 `xfs/` 公共头目录，干净环境（无 xfslibs-dev）编译失败。→ S0
2. **`-F` force 失效**：`init.c` 提示 `-F` 但未解析，`force` 恒 0，非 XFS / SB 损坏盘直接退出。→ S0 接入 flag，S2 实现 force 裸扫
3. **inobt 多层遍历不递归**：`recover_scan.c::scan_ag_inodes` 内部节点分支只读一层，>2 层 inobt 漏 chunk。→ S1
4. **`recover.h` 重复声明**：`recover_repair_rmap_to_bmbt` 声明两次。→ S0
5. **重格式化 / 其他 FS 场景缺口**：无 force 裸扫路径。→ S2
6. **V4 pre-CRC 兼容未全面审计**。→ S3
7. **DB drop（MySQL/ES）无签名感知**。→ S4
8. **parent pointer / bigtime 等特性未检测**。→ S5
9. **Pass 3 / G2 / G4 逐块读性能瓶颈**。→ S6
10. **全通道 malloc/free 配对与边界检查未审计**。→ S7

## 详细记录

### 审计 + 计划（2026-06-23）
- 在 175.178.72.227 验证服务器可达、工具链齐全、vdb/vdc 可用。
- 本地 fresh clone master（`139a76a`）；rsync 到服务器。
- 服务器 `meson setup build && meson compile` 失败，定位到 `xfs.h:9 <xfs/linux.h>` 找不到，根因如上 #1。
- 通读 `recover.h` / `init.c` / `recover_scan.c`，记录 bug 与场景缺口。
- 写出 `docs/improvement-plan.md`（S0–S7 拆分）。
- 本步只产出计划文档，不改代码；下一步 S0 开始改码。
