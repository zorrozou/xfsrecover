# 测试结果

> 最近一次完整 run_all (M0–M9): **28/28 PASS, 0 regression**
> 日期: 2026-06-08
> 服务器: ubuntu@101.33.207.161 (Ubuntu 24.04 / kernel 6.8 / xfsprogs 6.6)

## 全量回归矩阵

| Milestone | 用例数 | 时长 (累计) | 关键覆盖 |
|---|---:|---:|---|
| M0 | 2 | ~1 min | 基础设施 + baseline |
| M1 | 3 | ~5 min | dinode_verify · NREXT64 · freed scan |
| M2 | 4 | ~3 min | sparse holemask · AGFL · dirty FS · 长度分层 |
| M3 | 2 | ~2 min | bb_owner 归属 · BMBT 注入 |
| M4 | 4 | ~3 min | sf-dir · sf-symlink · path-tree · sf 注入 |
| M5 | 2 | ~2 min | journal 不再 segfault · DEXT 注入 sha256 ★ |
| M6 | 3 | ~3 min | dir3 hash/node · 多块 PDF carving · dedup |
| M7 | 3 | ~3 min | refcountbt · reflink 共享 · OWN_COW |
| M8 | 3 | ~3 min | CLI · checkpoint 续跑 · progress 行 |
| M9 | 2 | ~2 min | RMAP→BMBT 重建 sha256 ★ · 极端损坏鲁棒 |
| **总** | **28** | **~30 min** | **0 regression** |

## 关键里程碑（按"价值密度"）

### M5.1 journal DEXT 恢复（首次 sha256 一致）★

**场景**：写文件 + fsync → rm → xfs_io shutdown -f → 强制 umount

```
1. write 4MB victim.bin (md5=...)
2. xfs_freeze 让 inode metadata 落盘
3. rm victim.bin (生成 ifree commit 进 journal)
4. xfs_io shutdown -f (阻止 inode buffer / inobt 落盘)
5. umount -l
```

journal_scan.txt 实际抓到：
```
[ILF ino=132 fields=0x5 dsize=32]
[INODE-CORE ino=132 mode=0100664 size=4194304 fmt=2 nextents=2]
[DEXT 2 records, 32 bytes]                                ← 删前 extent map
...
[ILF ino=132 fields=0x1 dsize=0]
[INODE-CORE ino=132 mode=00 size=0 fmt=2 nextents=0]      ← rm commit
```

`jinj_seen[]` earliest-wins dedup 选第一份 snapshot → recover_output_inode → **`RECOVER/files/132_high.recovered` sha256 与原文件一致**。

> 项目第一个真正在"删除"场景下产出 sha256 一致文件的里程碑。

### M9.0 RMAP→BMBT 重建（inode 物理损坏 sha256 一致）★

**场景**：inode core 完全擦除，纯靠 RMAP 反向重建

```
1. write 4MB victim.bin (md5=319F...)
2. xfs_freeze 让 RMAP 落盘
3. dd if=/dev/zero seek=132 count=1 (抹掉 inode 字节)
   → xfs_db: magic=0, mode=0, format=0(dev), size=0
4. xfsrecover -q -J -N -r (skip journal 防止 M5 接管)
```

Pass 6 G1 输出：
```
[00:00:40] Pass 6: RMAP→BMBT reconstruction (G1)
G1: rebuilt ino=132 nseg=2 size=4194304
```

输出：**`RECOVER/files/132_medium.recovered` sha256 MATCH**。

> inode core 完全消失情况下首次 sha256 一致恢复，G1 走的是 RMAP 反向重建，不依赖 inode 元数据。

### M3.1 BMBT 注入归属

合成 V5 BMBT 块 `bb_u.l.bb_owner=999` 注入 vdb1 → 跑 xfsrecover：
```
manifest.json: {"type": "C2", "ino": 999, "name": "bmb_ino999_ext0", ...}
```
完整闭环验证 bb_owner 通路。

### M7.0 refcountbt 共享段捕获

3 个 reflink 兄弟 (src/cp1/cp2 各 4MB)：
```
AG 0 [0]: start=24 len=1024 refcount=3
```

### M8 工程化

- `-h / --help / -V / --version / -o <dir> / -N` 全部行为正确
- `.checkpoint` 写入 / 续跑 / 设备不匹配检测 OK
- `[HH:MM:SS] Pass N: ...` 进度行格式

### M2.2 dirty FS 现实评价

经过 xfs_db 直读盘上字节验证：
```
sync + xfs_io shutdown -f + umount -l 之后:
  inode 132: core.mode=0100664 nlink=1 size=4194304 nextents=1
  inobt:    free=0xffc0000000000000  (rm 操作未落盘)
```

→ 干净 rm 后 **inode-only 路径**召回率 ≈ 0 是 XFS 设计决定的，不是 bug。
真正的恢复杠杆在 M5 (journal DEXT) 和 M9 (RMAP G1)。

## 各通道实测命中数（M0 baseline → M9 终态）

vdb1 10G mkfs DEFAULT, 13 文件 L0–L4，全 rm + clean umount：

| Channel | M0 baseline | M9 终态 |
|---|---:|---:|
| C1_inode | 1 | 64 (-r 模式) |
| C2_bmbt | 0 | 1+ (含 G1 注入) |
| C3_dir | 1 | 246 (含 LEAF/NODE) |
| C4_journal | 9 | 8+（含 DEXT 解码） |
| C5_rmap | 26 | 26 |
| C6_carve | 3 | 3+ (多块) |
| C7_attr | 4 | 4 |

## 长度分层召回率（vdb1 干净 rm）

| Tier | 文件大小 | 召回率 | 备注 |
|------|---|---:|---|
| L0 | 0 byte | 100% | 占位文件，di_size=0 不触发 fork data 清空 |
| L1 | 1 / 64 / 256 / 700 B | 0% (clean rm) / 100% (M5 journal) | LOCAL fork 被 xfs_inode_uninit 清零；journal 路径才能救 |
| L2 | 1K / 4K | 0% / 100% | 同上 |
| L3 | 16K / 64K / 256K | 0% / 100% (M5 / M9) | EXTENTS inline，inode 清后唯靠 journal/RMAP |
| L4 | 1M / 4M / 16M | 0% / 100% (M5 / M9) | EXTENTS，跨 AG 多 extent |
| L5 | 64M / 256M | (-) | 超出单测时间预算 |
| L6 | 1G / 4G | (-) | 同上 |
| L7+ | 16G+ | 等大盘验证 | vdb3 500G 综合用例进行中 |

> "0% (clean rm)" 是 XFS 设计决定的天花板：xfs_inode_uninit 清空 di_mode/size/nextents/extent-list/format。
> 必须 fsync 走 journal 路径或 RMAP G1 才有 sha256 一致恢复。

## 已知现实评价

### 性能瓶颈

vdb1 fio 实测：

| 模式 | BW | IOPS |
|---|---:|---:|
| 4K 随机 iodepth=1 | 17 MB/s | 4327 |
| 4K 顺序 iodepth=1 | 24 MB/s | 5952 |
| 1M 顺序 iodepth=1 | 260 MB/s | 247 |
| 4K 顺序 iodepth=32 | 247 MB/s | 63300 |

xfsrecover 当前是 4K 单深度 pread → ~24 MB/s。100G FS Pass 3 ~12 min；500G 估 ~2 h；2T 估 ~16 h。

**优化空间**：批量 pread (一次 4MB) 或 io_uring iodepth=32 → 10× 提升。**M8 已落地 checkpoint 续跑机制缓解**，性能优化等真正大盘瓶颈触发再做。

### journal segfault（已解决）

M2 时发现 Pass 5 journal scan 在含活跃 RMAP 的 FS 上 segfault，靠 -J flag 绕过。M5 落地（commit `447205a`）后通过：
- xlog_unpack_record_data 还原 cycle data
- CIL 状态机正确解码 op 序列
- 防御性边界检查

之后**不再可重现**。M5.0 用例验证。`-J` flag 保留作 debug 选项。

## 历史里程碑结论

详细每个里程碑的实施总结见各 commit message：

```
72da72c Phase A: C1 inode recovery test suite — 7/8 files verified
764ff4d M1: dinode verify, NREXT64, freed-inode scan, CLI flags
610159d M2: sparse holemask, AGFL scan, -J flag
4c146b3 M3: bb_owner attribution + RMAP orphan dispatch
1212c85 M4: sf-dir / sf-symlink LOCAL parsing + path-tree synthesis
447205a M5: journal cycle data unpack + DEXT decode + C1 injection
4aa0ef5 M6: dir3 hash/node magic + multi-block carving + extent dedup
afd9d8c M7: refcountbt walk + RMAP OWN_COW staging dump
e36dc4d M8: progress reporting + per-pass checkpoint + CLI polish
8704b98 M9: G1 RMAP→BMBT extent reconstruction (last-resort backstop)
```

服务器上各里程碑的总结文档：

```
/mnt/work/testfw/M0_STATUS.md
/mnt/work/testfw/M1_DONE.md
/mnt/work/testfw/M2_DONE.md
/mnt/work/testfw/M3_DONE.md
/mnt/work/testfw/M4_DONE.md
/mnt/work/testfw/M5_DONE.md
/mnt/work/testfw/M6_DONE.md
/mnt/work/testfw/M7_DONE.md
/mnt/work/testfw/M8_DONE.md
/mnt/work/testfw/M9_DONE.md
```

## 大盘端到端验证（进行中 / 后续）

vdb3 500G 综合场景测试在 2026-06-08 启动，跑 ~1.5–2 h。
覆盖：小文件森林 + 中等带 xattr + 重碎片大文件 + reflink 共享 + 多种删除模式 + 物理损坏注入 + 280 文件 sha256 manifest。

结果会回填到本节。

vdb4 2T 端到端：按当前 IO 性能估 16+ h，建议先看 vdb3 结果再决定。

vdb5 7.4T 终极验收：留作发版前最终验证。
