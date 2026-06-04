# XFS 全盘数据恢复引擎 —— 实现与测试计划 (v2: 单次扫描架构)

## 核心设计决策：一次扫描，多路分发

工具对磁盘只有 **5 次 I/O pass**，而非每个"通道"独立扫描：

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
│    XSLM       → C7 symlink 目标路径                      │
│    ATTR_LEAF  → C7 xattr 条目                            │
│    XARM       → C7 remote xattr 值                       │
│    DQ (0x4451)→ 磁盘配额记录 (可忽略)                     │
│    RMAP/R3FC  → 残留的 rmap/refc btree 块(归 C5)         │
│    无 magic   → C6 文件签名 carving                      │
│    ★ 同 inode chunk 含多个 inode: 全部解析 (归 C1)        │
├─────────────────────────────────────────────────────────┤
│                    Pass 4: RMAP B+tree (V5 only)         │
│  跟 rmapbt 走，已分配块                                   │
│  → 反向映射: physical_block → {owner, offset}            │
│  → 与 Pass 2/3 结果交叉归因                               │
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

**I/O 总量估算**（以 100G FS, 50% 空闲为例）：
- Pass 1: ~128 AG × 3 blocks = 384 blocks ≈ 1.5MB
- Pass 2: 跟 inobt 走，~数万 blocks ≈ 几百 MB
- Pass 3: 50G 空闲块 ≈ **主要耗时**（但只读一次）
- Pass 4: 跟 rmapbt 走，有则 ~几十万 blocks
- Pass 5: journal 固定大小，通常 ~512MB

## 代码结构

处理逻辑按模块组织，但扫描 I/O 集中管理：

```
db/
  recover.h              # 共享类型 + recovery_context_t
  recover_scan.c         # ★ 统一扫描引擎 (Pass 1-5 的读盘+调度)
  recover_inode.c        # C1: inode 判定 + extent 遍历
  recover_bmbt.c         # C2: BMBT block → extent 解码
  recover_dir.c          # C3: 目录 block → entry 提取
  recover_rmap.c         # C5: RMAP btree 遍历
  recover_journal.c      # C4: journal 解析
  recover_carve.c        # C6: 文件签名识别
  recover_attr.c         # C7: symlink/attr 解析
  recover_correlate.c    # 合并/去重/输出
```

`recover_scan.c` 是调度核心：

```c
// 唯一对外入口
int run_recovery(recovery_context_t *ctx) {
    pass1_ag_headers(ctx);       // AG 头 + AGFL dispatch
    pass2_inode_btree(ctx);      // inobt 遍历 → C1
    pass3_free_space_scan(ctx);  // BNO 遍历 → magic dispatch
    if (has_rmapbt) pass4_rmap_btree(ctx);
    if (has_journal) pass5_journal(ctx);
    correlate_and_output(ctx);
}
```

每个 pass 内部调用各处理模块：

```c
// pass3 的核心循环
static int pass3_free_space_scan(recovery_context_t *ctx) {
    for each AG:
        walk_bno_tree(agno, callback: process_free_block);
}

static void process_free_block(void *buf, xfs_agblock_t agbno, ...) {
    uint32_t magic = be32_to_cpu(*(uint32_t*)buf);
    switch (magic) {
    case XFS_BMAP_MAGIC:
    case XFS_BMAP_CRC_MAGIC:
        recover_bmbt_process(buf, agbno, ctx);    // C2
        break;
    case XFS_DIR2_DATA_MAGIC:
    case XFS_DIR3_DATA_MAGIC:
    case XFS_DIR2_BLOCK_MAGIC:
    case XFS_DIR3_BLOCK_MAGIC:
        recover_dir_process(buf, agbno, ctx);     // C3
        break;
    case XFS_SYMLINK_MAGIC:
        recover_symlink_process(buf, agbno, ctx); // C7
        break;
    case XFS_ATTR_LEAF_MAGIC:
    case XFS_ATTR3_LEAF_MAGIC:
        recover_attr_leaf_process(buf, agbno, ctx); // C7
        break;
    case XFS_ATTR3_RMT_MAGIC:
        recover_attr_remote_process(buf, agbno, ctx); // C7
        break;
    default:
        if (*(uint16_t*)buf == XFS_DINODE_MAGIC)
            recover_inode_chunk_process(buf, agbno, ctx); // C1 残留
        else
            recover_carve_check(buf, agbno, ctx); // C6
    }
}
```

## 阶段规划（与之前一致，但实现顺序反映单次扫描架构）

### Phase 0：环境搭建 + 磁盘重分区 + baseline

**重分区**：
```
vdb1: 10G   (冒烟测试)
vdb2: 100G  (主力)
vdb3: 500G  (多AG)
vdb4: 2T    (极限)
vdb5: ~7.4T (超大规模)
```

**实现**：
- 服务器环境就绪（分区、挂载框架、代码部署）
- 测试框架 `/mnt/work/testfw/lib_xfs_test.sh`
- 当前工具 baseline 采集 (P0.3~P0.8)

### Phase 1：`recover_scan.c` + `recover.h` + C1 修复

**实现**：
- `recover.h`: 所有共享类型
- `recover_scan.c`: Pass 1 (AG header) + Pass 2 (inobt walk) 框架
- `recover_inode.c`: C1 判定重写 + extent 遍历 + LOCAL format
- `recover_correlate.c`: 基础版（单通道 C1 输出）

**不实现 Pass 3 的 magic dispatch 循环**（留给后续 Phase 逐一添加 case）

**测试**：T1.1~T1.9（与之前计划一致）

### Phase 2：`recover_bmbt.c` → 添加 Pass 3 第一个 magic case

**实现**：
- `recover_bmbt.c`: BMBT block 处理
- `recover_scan.c`: Pass 3 框架（BNO walk），当前只有一个 case: BMBT

**测试**：T2.1~T2.9

### Phase 3：`recover_dir.c` → 添加 Pass 3 第二个 magic case

**实现**：
- `recover_dir.c`: 目录 block 处理
- 在 Pass 3 的 dispatch 中增加 DIR magic cases
- `recover_correlate.c`: 增加名称映射逻辑

**测试**：T3.1~T3.8

### Phase 4：`recover_rmap.c` → Pass 4

**实现**：
- `recover_rmap.c`: RMAP btree 遍历
- 在 `run_recovery()` 中添加 Pass 4
- Correlator 增加 RMAP 归因逻辑

**测试**：T4.1~T4.6

### Phase 5：`recover_journal.c` → Pass 5

**实现**：
- `recover_journal.c`: journal 解析
- 在 `run_recovery()` 中添加 Pass 5

**测试**：T5.1~T5.5

### Phase 6：`recover_carve.c` → 补充 Pass 3 的 default case

**实现**：
- `recover_carve.c`: 文件签名表 + 检测
- 在 Pass 3 dispatch 的 default 分支中调用

**测试**：T6.1~T6.6

### Phase 7：`recover_attr.c` → 补充 Pass 3 最后几个 cases

**实现**：
- `recover_attr.c`: symlink + attr 处理
- 在 Pass 3 dispatch 中添加 XSLM / ATTR_LEAF / XARM cases

**测试**：T7.1~T7.5

### Phase 8：Correlator 完善 + 综合测试

**测试**：T8.1~T8.6（全通道综合）

### Phase 9：回归 + 性能基准

**测试**：全量回归 + P-Bench1~4

---

## 关键设计约束

1. **每个 Phase 只增加新的 magic case，不改 Pass 3 的循环结构**
2. **Pass 1/2 在每个 Phase 保持一致**，只是 C1 的判定逻辑在 Phase 1 定型
3. **Correlator 随 Phase 递增逐步增强**，但总是以非破坏方式追加信息
4. **每个 Phase 都要重跑所有历史测试**，确保新增 case 不影响已有 case

---

## 每个 Phase 的 Checklist（不变）

- [ ] 代码实现，`make` 通过
- [ ] 部署到服务器
- [ ] 该 Phase 专属测试全部 PASS
- [ ] 所有历史 Phase 测试重跑 PASS（零 regression）
- [ ] 至少 2 种 FS 大小 + 2 种参数组合验证
- [ ] 测试日志保存到 `/mnt/work/logs/`
