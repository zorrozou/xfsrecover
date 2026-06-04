# XFS 全盘数据恢复引擎 —— 架构设计与实现计划

## 核心设计决策：一次扫描，多路分发

工具对磁盘只有 **5 次 I/O pass**，而非每个通道独立扫描：

```
┌─────────────────────────────────────────────────────────┐
│                    Pass 1: AG 头部                       │
│  每 AG 读 AGF + AGI + AGFL (各1块)                       │
│  → 收集 unlinked list (C1)                               │
│  → 收集 BNO/CNT/RMAP root (供 Pass 3/4)                  │
│  → 扫描 AGFL 块：magic dispatch (BMBT/Dir/Symlink/Attr)   │
├─────────────────────────────────────────────────────────┤
│                    Pass 2: Inode B+tree 遍历              │
│  跟 inobt 走，只读已分配的 inode chunk                     │
│  → C1: 判定删除 → 遍历 extent tree → 记录数据块位置       │
│  → 同时处理 LOCAL format (内嵌数据)                        │
├─────────────────────────────────────────────────────────┤
│                    Pass 3: 空闲块扫描 ★ 主要 I/O         │
│  跟 BNO btree 走所有 free extent                          │
│  每个空闲块读一次，按 magic dispatch:                      │
│    BMAP/BMA3  → C2 提取 extent 记录                      │
│    XD2D/XDD3  → C3 提取目录 entry                        │
│    XDB2/XDB3  → C3 单块目录                               │
│    XSLM       → C7 symlink 目标路径                      │
│    ATTR_LEAF  → C7 xattr 条目                            │
│    XARM       → C7 remote xattr 值                       │
│    无 magic   → C6 文件签名 carving                      │
├─────────────────────────────────────────────────────────┤
│                    Pass 4: RMAP B+tree (V5 only)         │
│  跟 rmapbt 走，遍历所有已分配块                            │
│  → 每个 INODE owner 去 inobt 查 inode 是否还在            │
│  → inode 已消失 → 孤儿块 → magic dispatch（同 Pass 3）    │
│  → inode 还在   → 记录映射供 Correlator 归因              │
│  → 其余导出到 rmap_dump.txt                               │
│                                                          │
│  ★ 关键：覆盖 BNO 扫不到的文件系统损坏场景                 │
├─────────────────────────────────────────────────────────┤
│                    Pass 5: Journal (独立区域)             │
│  只读 journal 环形缓冲区                                  │
│  → IUNLINK, EFI, INODE snapshot, BUF snapshot            │
└─────────────────────────────────────────────────────────┘
                            │
                    ┌───────┴───────┐
                    │  Correlator   │
                    │  合并/去重/命名│
                    └───────┬───────┘
                            │
                    RECOVER/ + manifest.json
```

### 为什么 BNO + RMAP 扫描覆盖 ≈ 全盘扫描效果

全盘扫描能发现所有孤儿块，但代价是读取每个块——包括大量仍在使用、不需要恢复的块。BNO 引导扫描只读空闲块，省了大量 I/O，但存在盲区：**文件系统损坏时，某些块在 BNO 中仍标记为"已分配"，但其 owner inode 已经丢失**。

RMAP 树正好填补这个盲区：RMAP 记录了**每个已分配块 → owner** 的反向映射。

```
场景                              BNO 覆盖    RMAP 覆盖
──────────────────────────────────────────────────────
正常误删除（块回收到空闲池）         ✓           ✗ (已不在 RMAP)
文件系统损坏（inode 丢失，            ✗ (BNO 以为    ✓ (块在 RMAP，
但块还标记为已分配）                  已分配)        owner inode 不存在)
──────────────────────────────────────────────────────
      合并覆盖 ≈ 全盘扫描效果
      但 I/O 量远小于全盘扫描
```

Pass 4 增强逻辑：

```
for each RMAP record:
    if owner_type == INODE:
        查 inobt: 这个 inode 还在吗?
            ├─ inode 已消失 → 孤儿块 → magic dispatch (C2/C3/C6/C7)
            └─ inode 还在   → 记录 (inode, block) 映射供 Correlator
    else:
        写入 rmap_dump.txt
```

**I/O 对比**（以 10G FS, 75% 满为例）：

| 扫描方式 | 读取量 | 覆盖场景 |
|----------|--------|----------|
| 全盘扫描 | ~2.6M blocks (10G) | 所有 |
| BNO only | ~0.65M blocks (2.5G) | 正常删除 |
| **BNO + RMAP** | ~0.65M + RMAP 记录数 | **所有** |

## 恢复通道

| 通道 | 模块 | 状态 | 说明 |
|------|------|------|------|
| C1 | recover_inode.c | 基本验证 | inode 判定（5 级删除置信度）+ extent 遍历 + LOCAL format |
| C2 | recover_bmbt.c | 代码完成，未测 | 孤儿 BMBT 块 extent 提取 |
| C3 | recover_dir.c | 已验证 | 孤儿目录块 entry 提取，注入 50 entries 正确识别 |
| C4 | recover_journal.c | 已验证 | Journal 日志记录扫描 |
| C5 | recover_rmap.c | 导出完成，交叉比对待实现 | RMAP btree 遍历 + 孤儿块检测（与 inobt 交叉比对，覆盖损坏场景） |
| C6 | recover_carve.c | 已验证 | 文件签名雕刻（PDF %PDF, PNG \x89PNG） |
| C7 | recover_attr.c | 已验证 | symlink 目标路径 + xattr leaf + xattr remote value |

## 代码结构

```
db/
  recover.h              # 共享类型 + recovery_context_t
  recover_scan.c         # 统一扫描引擎 (Pass 1-5 的读盘+调度)
  recover_inode.c        # C1: inode 判定 + extent 遍历
  recover_bmbt.c         # C2: BMBT block → extent 解码
  recover_dir.c          # C3: 目录 block → entry 提取
  recover_rmap.c         # C5: RMAP btree 遍历
  recover_journal.c      # C4: journal 解析
  recover_carve.c        # C6: 文件签名识别
  recover_attr.c         # C7: symlink/attr 解析
  recover_correlate.c    # 合并/去重/输出
```

输出结构：

```
RECOVER/
├── files/           ← 恢复的数据文件
├── symlinks/        ← 符号链接目标路径
├── xattr/           ← 扩展属性条目
├── rmap_dump.txt    ← RMAP 反向映射导出
├── journal_scan.txt ← Journal 扫描结果
└── manifest.json    ← 统一恢复清单（含统计信息）
```

---

## 当前进展（2026-06-04）

### 已完成的实现

- 5-pass 扫描引擎（recover_scan.c）
- 7 通道全部代码实现
- C1/C3/C4/C5/C6/C7 通过合成块注入测试
- C6: PDF + PNG 文件签名识别
- C7: symlink + xattr leaf(local) + xattr remote value 全部验证
- C3: 目录块 50 entries 正确识别，名称→inode 映射存入内存表
- 确定性注入测试框架（AG_BLOCKS + offset 方式）
- 统一输出模块（RECOVER/ + manifest.json）

### 待完成的工作

1. **Pass 4 RMAP 交叉比对** — RMAP owner → inobt 查询，发现孤儿块 → magic dispatch。覆盖文件系统损坏场景，使 BNO + RMAP 合并覆盖 ≈ 全盘扫描效果
2. **C2 BMBT 测试** — 合成含 extent 记录的 BMBT 块，注入验证
3. **C1 脏文件系统测试** — 填充 75% 后删除文件，端到端恢复验证
4. **Phase 8: Correlator 综合测试** — C3 名称 → C1 inode 关联，目录路径重建，manifest.json 含真实文件名
5. **Phase 9: 大规模测试** — vdb2(100G) / vdb3(500G) / vdb4(2T)
6. **C7 xattr remote 引用** — xattr leaf entry 关联到 remote value block（更真实场景）
7. **CLI 参数化** — 从 CloudSysTech 版合并 `-m/-n/-d` 参数

### 每个 Phase 的 Checklist

- [ ] 代码实现，`make` 通过
- [ ] 部署到服务器
- [ ] 该 Phase 专属测试全部 PASS
- [ ] 所有历史 Phase 测试重跑 PASS（零 regression）
- [ ] 至少 2 种 FS 大小 + 2 种参数组合验证
- [ ] 测试日志保存到 `/mnt/work/logs/`

---

## 文件长度分级测试计划

### 测试矩阵总览

| 测试集 | 通道 | 文件规模 | 分片验证 | 数据完整性 | 设备 |
|--------|------|----------|----------|------------|------|
| T1 | C1 | 4KB ~ 32KB | LOCAL format | sha256 | vdb1 |
| T2 | C1 | 1MB ~ 100MB | extent format (1~n 分片) | sha256 | vdb1 |
| T3 | C1 | 500MB ~ 2GB | BMBT format (多分片) | sha256 | vdb1 |
| T4 | C1 | 5GB ~ 8GB | BMBT format (大量分片) | sha256 | vdb1 |
| T5 | C1 | 20GB ~ 50GB | 重度碎片化 | sha256 | vdb2 |
| T6 | C2 | 合成 BMBT block | leaf/internal node | extent 记录验证 | vdb1 |
| T7 | C3 | 10 ~ 500 entries | 单块→多块→node | entry 数量+名称 | vdb1 |
| T8 | C6 | 1~n blocks | 跨块文件头部 | 签名+内容 | vdb1 |
| T9 | C7 | symlink 短/长路径 | xattr local/remote | 路径+值 | vdb1 |

### T1: C1 小文件（LOCAL format, < 4KB）

**XFS 小文件数据内嵌在 inode 里（LOCAL format），不分配数据块。**

| 子用例 | 文件大小 | 验证点 |
|--------|----------|--------|
| T1.1 | 100B | LOCAL format, 内嵌数据完整恢复 |
| T1.2 | 1KB | 同上 |
| T1.3 | 3KB | 接近 inode 内嵌上限 |

**构造方法**：
```
mkdir -p testdir
echo "small content 1" > testdir/f1.txt              # ~100B
dd if=/dev/urandom of=testdir/f2.bin bs=1K count=1   # 1KB
dd if=/dev/urandom of=testdir/f3.bin bs=3K count=1   # 3KB
sync; sha256sum testdir/* > /tmp/orig_hashes.txt
rm -rf testdir/*; sync
umount && run recovery
sha256sum -c /tmp/orig_hashes.txt  # 对比
```

### T2: C1 中文件（extent format, 1MB ~ 100MB）

**文件数据占用独立数据块，inode 的 extent 表直接记录块位置。**

| 子用例 | 文件大小 | 块数(4K) | 验证点 |
|--------|----------|----------|--------|
| T2.1 | 1MB | 256 | 单 extent 恢复 |
| T2.2 | 10MB | 2560 | 单 extent 恢复 |
| T2.3 | 100MB | 25600 | 可能多 extent，验证块数 |
| T2.4 | 50MB (碎片化) | 12800 | 多 extent → 每个分片数据正确 |

**碎片化构造方法**（T2.4）：
```
# Phase 1: 填盘制造碎片
for i in $(seq 1 200); do
    dd if=/dev/urandom of=filler_$i bs=1M count=10
done
# Phase 2: 间隔删除制造空洞
for i in $(seq 1 2 200); do rm filler_$i; done
sync
# Phase 3: 创建目标文件（会分散到空洞里）
dd if=/dev/urandom of=target.bin bs=1M count=50
xfs_bmap -vp target.bin  # 记录 extent 数量和分布
sha256sum target.bin > /tmp/orig_hash
rm target.bin; sync
umount && run recovery
# 验证: extent 数 = 原始 extent 数, sha256 一致
```

### T3: C1 大文件（BMBT format, 500MB ~ 2GB）

**extent 数量超过 inode 内嵌容量时，extent 表溢出到独立的 BMBT 块。**

| 子用例 | 文件大小 | 预期特征 | 验证点 |
|--------|----------|----------|--------|
| T3.1 | 500MB | BMBT leaf node | extent 遍历正确 |
| T3.2 | 1GB | BMBT multi-level | 多层 B+tree 遍历 |
| T3.3 | 2GB | BMBT multi-level | 所有 extent 恢复 |

### T4: C1 超大文件（5GB ~ 8GB, vdb1 极限）

| 子用例 | 文件大小 | 碎片化 | 验证点 |
|--------|----------|--------|--------|
| T4.1 | 5GB | 低碎片（顺序分配） | 全文件 sha256 |
| T4.2 | 7GB | 高碎片（提前填盘+间隔删） | 每个 extent 块数+偏移正确 |

### T5: C1 超大 + 重度碎片（vdb2, 20GB ~ 50GB）

```
设备: vdb2 (100G)
填盘至 80% → 随机删除 40% 文件 → 创建 20~50G 目标文件
→ 产生大量分散 extent（预计 1000+ 个）
→ 删除后恢复 → 验证 extent 数量一致 + sha256 一致
```

### T6: C2 BMBT 孤儿块

**构造合成的 BMBT leaf 块，extent 记录指向已知数据块。**

| 子用例 | BMBT 类型 | 验证点 |
|--------|-----------|--------|
| T6.1 | leaf, 1 extent | 提取 1 条 extent 记录 |
| T6.2 | leaf, 10 extents | 提取 10 条记录 |
| T6.3 | internal node → 2 leaf children | 递归遍历 |

合成方法类似 C6/C7 测试——Python 构造 block → dd 注入到 AG 1 高 agbno。

### T7: C3 目录块

| 子用例 | 文件数 | 格式 | 验证点 |
|--------|--------|------|--------|
| T7.1 | 10 | 短名（sf format） | LOCAL inode dir |
| T7.2 | 50 | 单块（BLOCK format） | XFS_DIR3_BLOCK_MAGIC, 50 entries |
| T7.3 | 200 | 多块（LEAF format） | XFS_DIR3_DATA_MAGIC, 200 entries |
| T7.4 | 1000 | Node（B+tree） | XFS_DA3_NODE_MAGIC, directory B+tree |

### T8: C6 文件雕刻

| 子用例 | 签名类型 | 块数 | 验证点 |
|--------|----------|------|--------|
| T8.1 | PDF | 1 block | 已通过（tc67） |
| T8.2 | PNG | 1 block | 已通过（tc67） |
| T8.3 | GZIP | 1 block | 0x1f 0x8b 签名 |
| T8.4 | ELF | 1 block | 0x7f ELF 签名 |

### T9: C7 扩展属性

| 子用例 | 类型 | 验证点 |
|--------|------|--------|
| T9.1 | symlink 短路径 (< 156B) | 内嵌 inode（LOCAL） |
| T9.2 | symlink 长路径 (> 156B) | remote block（已通过 tc67） |
| T9.3 | xattr 小值 (< block) | local entry（已通过 tc67） |
| T9.4 | xattr 大值 (> block) | remote value block（已通过 tc67） |
| T9.5 | xattr leaf + remote 关联 | 叶块 entry 引用 remote value block |

---

### 验证标准（所有测试通用）

| 验证项 | 方法 |
|--------|------|
| 文件大小 | `stat -c %s` 与原始一致 |
| 文件内容 | `sha256sum` 与原始一致 |
| extent 数量 | 恢复的 extent 数 = `xfs_bmap -vp` 记录数 |
| 文件名关联 | manifest.json 中的 name 与原始文件名一致 |
| 跨通道无重复 | 同一 inode 不被 C1/C2/C6 重复输出 |

### 实现顺序

```
Phase A: T1+T2 (C1 小/中文件)     ← 先验证核心恢复能力
Phase B: T7+T9 (C3 目录 + C7 attr) ← 补充已有测试
Phase C: T3+T4 (C1 大/超大文件)    ← 验证 BMBT 遍历
Phase D: T6 (C2 BMBT orphan)       ← 补齐 C2
Phase E: T5 (vdb2 重度碎片)       ← 压力验证
Phase F: T8 (C6 更多签名)          ← 扩展雕刻能力
```

---

## 测试方法论

### 确定性块注入

所有通道测试采用统一的注入方式，避免依赖 mkfs 残留数据：

1. `mkfs.xfs -f -m crc=1 /dev/vdb1` 创建干净 FS
2. `mount` → 创建 dummy 文件 → `sync; rm` → `umount`（初始化 BNO tree）
3. 计算注入 FSB：`AG_BLOCKS + offset`（AG 1 的高 agbno，远在元数据之后）
4. `dd` 注入合成块到设备
5. 运行 `xfsrecover`，验证注入块被对应通道检测

```
tc67:  agbno 10000 (PDF=10000, PNG=10001, symlink=10002, attr_leaf=10003, attr_rmt=10004)
tc3:   agbno 30000
```

### 不同通道用不同 offset，避免前次运行残留碰撞。

---

## 关键 Bug 修复与经验

### C7 symlink: sl_bytes 偏移量错误
`struct xfs_dsymlink_hdr` 共 56 字节，布局为：
sl_magic(4) + sl_offset(4) + sl_bytes(4) + sl_crc(4) + sl_uuid(16) + sl_owner(8) + sl_blkno(8) + sl_lsn(8)

**sl_bytes 在偏移 8**，而不是 24。Python 合成块写错导致 C 代码读到 path_len=0，直接 `return 0` 静默跳过。

### C7 xattr leaf: 漏掉 da3_blkinfo.owner 字段
`struct xfs_da3_blkinfo` 是 **56 字节**（含 `__be64 owner` 在偏移 48），不是 48 字节。
`struct xfs_attr3_leaf_hdr` 从偏移 56 开始，总计 80 字节。
漏掉 owner 导致 8 字节偏移，count 读到 0。

关键值：count 在偏移 56，entry 在偏移 80。

### C3 目录块: xfs_bmap 解析问题
`xfs_bmap` 输出用 **tab 缩进** 不是空格。50 个文件产生单块目录（XFS_DIR3_BLOCK_MAGIC = 0x58444233）。
用 `xfs_db -c "inode N" -c "p u3.bmx"` 可靠提取 extent 信息。
500+ 文件触发 B+tree node 格式（XFS_DA3_NODE_MAGIC），不适用于 C3 测试。

### mkfs 不会清零设备
前次运行的块会跨 mkfs 存活。所有通道在测试中既找到注入块也找到历史残留，
这验证了扫描的广度，属于预期行为。

### be32_to_cpu 在 x86_64
执行字节交换（`__swab32`）。XFS magic 常量定义为大端序。`*(uint32_t*)buf` 读取为 LE，
然后 be32_to_cpu 交换为 BE 值用于比较。

### 合成 XFS 盘上结构
必须匹配精确的 C struct 布局（含编译器填充和所有字段）。漏掉单个字段（如 owner）会导致所有后续字段偏移错误。始终用 `xxd -l N` 验证十六进制与预期布局匹配。

### XFS V5 结构大小参考

| 结构 | 大小 | 用途 |
|------|------|------|
| xfs_dsymlink_hdr | 56 | Symlink remote block header（sl_magic 在 0, sl_bytes 在 8） |
| xfs_da3_blkinfo | 56 | DA B+tree block info（magic 在 8, owner 在 48） |
| xfs_attr3_leaf_hdr | 80 | Attr leaf block header（count 在 56, entries 在 80） |
| xfs_attr3_rmt_hdr | 56 | Attr remote value block header（rm_magic 在 0, 值在 56） |
| xfs_dir3_data_hdr | 64 | Dir data block header（blk_hdr 48 + best_free[3] 12 + pad 4） |

---

## Magic 常量速查

| Magic | 值 | 通道 | 说明 |
|-------|-----|------|------|
| XFS_SYMLINK_MAGIC | 0x58534c4d | C7 | 符号链接 remote block |
| XFS_ATTR3_LEAF_MAGIC | 0x3bee | C7 | V5 attr leaf block（偏移 8, 16bit） |
| XFS_ATTR_LEAF_MAGIC | 0xfbee | C7 | V4 attr leaf block（偏移 8, 16bit） |
| XFS_ATTR3_RMT_MAGIC | 0x5841524d | C7 | V5 attr remote value block |
| XFS_DIR3_BLOCK_MAGIC | 0x58444233 | C3 | V5 单块目录 |
| XFS_DIR3_DATA_MAGIC | 0x58444433 | C3 | V5 多块目录 |

---

## 服务器信息

| 项目 | 值 |
|------|-----|
| 主机 | ubuntu@101.33.207.161 |
| 测试设备 | /dev/vdb1 (10G, 4 AGs, 655360 blocks/AG) |
| 工作目录 | /mnt/work |
| 源码路径 | /mnt/work/xfs_recover/ |
| 二进制 | /mnt/work/xfs_recover/db/xfsrecover |
| 测试脚本 | /mnt/work/testfw/ |
| 日志 | /mnt/work/logs/ |
| 输出 | /mnt/work/recover_out/ |

## 构建与部署

```bash
# 同步代码
rsync -avz ./ ubuntu@101.33.207.161:/mnt/work/xfs_recover/

# 编译
ssh ubuntu@101.33.207.161 'cd /mnt/work/xfs_recover && make clean && make -j$(nproc)'

# 运行测试
rsync -avz testfw/tc67_carve_attr.sh ubuntu@101.33.207.161:/mnt/work/testfw/
ssh ubuntu@101.33.207.161 'cd /mnt/work && sudo bash testfw/tc67_carve_attr.sh'
```

## 使用

```bash
sudo ./db/xfsrecover /dev/sdb1
# 恢复数据输出到 ./RECOVER/
```
