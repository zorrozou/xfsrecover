# 已知边界与后续功能

当前修复与验证依据见 [2026-10 审查](audit-2026-10.md)。以下能力仍需要专门格式支持或真实损坏样本，不能从已有 PASS 推定已实现。

## 优先级 P1：恢复证据和格式完整性

- **块重用判断**：联合 bnobt、rmapbt、refcountbt、inode generation 与日志时间线，输出当前占用冲突和不确定区间。当前空闲、当前归属正确、CRC 正确，都不能证明历史数据从未被重写。清单暂用 `UNVERIFIED`/`PARTIAL`，不虚报 INTACT。
- **journal 扩展**：外部日志设备、异字节序 h_fmt、buffer-log item 重建目录/属性、多次历史版本导出、超过 512 MiB 的流式扫描。当前只处理本机日志格式的已提交 inode CORE/DEXT/DBROOT/DDATA；不做源盘 replay。
- **目录证据**：大于一个 fsblock 的目录块完整组装、V4 owner 补全、硬链接多路径、同名历史候选冲突和 parent-pointer 属性解析。当前路径是候选名称，不能证明 inode 复用前后名称一致。
- **xattr**：当前 leaf 导出名字/长度信息，remote 导出有 owner/offset 的片段；尚未自动重组完整属性值或恢复 ACL/安全标签。
- **新 XFS 特性**：vendored libxfs 较旧，未知 incompat 特性会告警；metadata directory、realtime groups、较新 parent pointer 格式需专门适配，不能声称普遍支持。传统 RT extent 地址已修正并有单元测试，尚缺真实 RT 镜像的端到端覆盖。

## 优先级 P2：大盘和任务恢复

- 完整持久化 manifest、候选、claims、generation/LSN 索引及设备身份，再实现可靠断点续跑。当前 checkpoint V1 只有进度位图，重启必须重新扫描；跳过已做 pass 会丢恢复结果。
- 评估现有 4 MiB free-space 批量读取在大盘上的效果，补充 I/O 调度、claims 区间索引、目录名称索引、RMAP 诊断集合索引。已将 journal/RMAP 候选分组改为哈希索引、manifest 尾部追加改为 O(1)，但其他大规模路径仍有线性或平方级成本。
- 更多读取失败注入、输出盘 ENOSPC、损坏树的总节点访问预算，以及实际 TB 级压力测试。当前有单树深度、extent 数、journal 和 RMAP 内存上限，不构成所有畸形镜像的资源消耗上界。
- C6 格式感知重组、跨块结束标记、碎片候选拼接。当前连续 carving/G4 段扫描是启发式，会包括邻接残留或漏掉碎片，格式命中不是完整性证明。

## 原理边界与历史说明修正

- 普通 XFS 文件即使小于 4 KiB，也使用 extent 数据块；LOCAL 用于短目录/短软链接等，并非 ext4 inline_data。XFS 不把多个普通小文件尾部拼在同一个 fsblock；reflink 共享块也不是小文件 tail packing。
- 删除后丢失的是 inode 映射、文件大小等证据，数据是否仍在取决于后续写入/discard；不能把某次小文件测试的 0% 召回视为理论定律。
- RMAP 是当前块归属信息，不是历史文件目录；释放后对应记录可以消失。只有最大逻辑 extent 末端时，无法判断最后一个块的有效长度或末尾 hole。
- 原 roadmap 的固定物理偏移差不能直接归因于 dirty inode/RMAP 不一致。编码 FSB 被当作线性块号已经足以导致同类错读；本轮已修正并在非 2 次幂 AG 上逐字节验证。
- 已 discard 或被新数据覆盖且没有其他副本的字节，恢复程序无法凭空重建。
