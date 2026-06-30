# 已知限制与待办

本文汇总尚未实现的能力与已知限制。已实现的特性见 `README.md`，历史设计详情见 `docs/archive/`。

## 待实现的功能

### M10 — RMAP 一致性交叉校验
vdb3 大盘测试暴露的现象：某些 dirty FS 状态下 inode 的 extent 字段（`startblock`）与 RMAP 反查结果不一致（实测差 0x180000 fsblock ≈ 6 GiB）。工具当前信任 inode 字段 → 按错误位置读盘 → 输出文件大小正确但内容是别处的字节（sha256 不匹配）。

**推荐方案 A（交叉校验）**：Pass 2 处理每个 alive inode 后，查 RMAP `owner=ino` 的记录与 inode extent map 对比，不一致则用 RMAP 重建（走 G1 路径）并降级置信度。需先把整个 RMAP 加载成 hash table（owner → segments）避免 O(N²)。完整三方案对比与代码草图见 `docs/archive/m10-rmap-consistency.md`。

触发条件：真实生产场景出现"工具按 inode 读出错内容"的问题时再实现。

### B5 — parent pointer
目录路径重建目前靠 dir3 owner + dir_entries 链。parent pointer（`-n parent=1`）能给每个 inode 直接记录父目录，路径重建更鲁棒。**需 kernel ≥ 6.13 + xfsprogs ≥ 6.13**，当前 Ubuntu 24.04（kernel 6.8 / xfsprogs 6.6）不支持，等 OS 升级。

### E2 — realtime subvolume
实时设备（rtdev）上的文件走独立的 rtbitmap 分配，工具当前不处理。需 rt 设备硬件配置（loopback rtdev 或独立块设备）。

### F1/F2 — 大盘 IO 性能优化
Pass 3 当前 4K 单深度 pread ~24 MB/s。100G 需 ~12 min、500G ~1 h、2T ~4 h。批量 pread（一次 4 MiB）或 io_uring iodepth=32 可提升 ~10×。M8 已落地 per-pass checkpoint 续跑缓解长时任务；性能优化等真正大盘瓶颈触发再做。

### R5 — manpage / CHANGELOG / 命名收尾
`man/xfsrecover.8`（标准 manpage）+ `CHANGELOG.md`（从 commit 历史整理）+ 把 README 里"基于 xfsprogs xfs_db 改造"措辞改为"独立项目，依赖 vendored libxfs/libxlog/libfrog"。半天工作量。

### R6 — D3 完全自包含（可选，长期）
把对 libxfs 的 9 个 API 依赖收敛到自写的 `xfs_compat/`，最终删除 vendored third_party，实现零外部依赖、跨发行版完全一致。预计 3–5 天，风险较高（容易抄错位移）。

## 已知限制（设计天花板，非 bug）

| 限制 | 原因 |
|---|---|
| clean rm + clean umount 后小文件 LOCAL/inline 召回为 0 | XFS `xfs_inode_uninit` 删除时清空 inode 的 di_mode/size/nextents/extent-list/format；数据 extent 字节未清零但元数据已失，靠 journal/G4 兜底 |
| ≤ 1 KiB 子块小文件 0% | 4 KiB 物理块容纳多个小文件 + padding，删除后块字节模式与原 fingerprint 不一致，G4 无法分隔 |
| 碎片文件 carve 可能 PARTIAL | C6 carve 续读只取首段连续块；G4 段按连续非零切分，跨段碎片需 inode metadata 反推才能重组 |
| sparse 文件 PARTIAL | 物理 chunks 都被 G4 捞出，但布局离散无法重组为单一文件，需用户后处理 |
| reformat 场景召回低 | mkfs 覆盖 SB/AG 头/journal/inode chunk 区，落在此处的原始数据被物理覆盖 |
| loop 镜像 discard=hole-punch | 测试用 `-K`/`nodiscard` 模拟"数据未被 discard"；真实物理盘 TRIM 行为依硬件，召回可能更低 |

## 代码健壮性待加固（来自代码审计）

- **`write_all` 返回值未检查**（`recover_carve.c` / `recover_correlate.c` 多处）：输出盘写满/EIO 时静默截断但 manifest 仍计入完整字节数。
- **`ftruncate` 截断逻辑**对 journal 快照可能误删有效数据（`di_size` 小于实际恢复字节时）。
- **AGFL 扫描边界**：按 `sb_sectsize/4` 迭代而非真实 AGFL 大小，4K 扇区盘上多读 ~900 条 stale 项（有 bounds 兜底不崩，但浪费且可能假阳性）。
- **EFI extent 数组**只校验 `item_size >= sizeof(xfs_efi_log_format_t)`，未按 `item_size` 限制循环，crafted journal 可越界读。
- **编译/加固 flag 缺失**：meson 仅 `warning_level=1`（无 `-Wextra`/`-Werror`），无 `-fstack-protector-strong`/`-D_FORTIFY_SOURCE=2`/sanitizer。

这些对召回率中性，但工具读的是不可信/损坏数据，加固能提升鲁棒性。详见 git 历史中的代码审计记录。
