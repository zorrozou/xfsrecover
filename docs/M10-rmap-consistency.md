# 待实现：M10 RMAP 一致性交叉校验

> **状态**: 📌 待实现
> **优先级**: 中（vdb3 大盘验证暴露的真实场景，但只在不寻常的 dirty FS 状态触发）
> **触发条件**: 大盘验证 / 真实生产场景出现"工具按 inode 读出错内容"的问题
> **创建日期**: 2026-06-09

## 背景：vdb3 大盘测试发现的现象

vdb3 500G 综合测试 PHASE D `cp --reflink + 部分 rm + xfs_freeze + umount` 序列结束后：

```
inode 537386459 (src_1.bin, 仍存活, mode=0100664 nlink=1 size=20971520)

盘上 raw inode bytes 解码:
  l1 = 0x0000_803B_D800_1400
  startblock = (l1 >> 21) = 67231424   ← 错的！

mount 后 filefrag/fiemap:
  physical fsblock = 65658560          ← 对的（与 RMAP 一致）

RMAP 记录:
  AG 2 recs[119]: agbno=122560 blockcount=5120 owner=537386459
  → fsblock = 65536000 + 122560 = 65658560 ✓

二者差: 67231424 - 65658560 = 1572864 = 0x180000 fsblocks (≈ 6 GB)
```

xfsrecover 当前**信任 inode 字段**，按 67231424 读盘 → 内容错的。
mount 后 kernel **可能用 RMAP 反向校正 in-memory ifork**（猜测，未确证），所以应用层读到正确内容。

## 影响

- xfsrecover 输出文件大小正确，但内容是**别的位置的字节**
- audit 时 sha256 不匹配 → 显示"召回 0%"，但工具行为按设计正确
- 真实生产场景中遇到"freeze + dd raw + 异常"组合时同样问题

## 修复思路：RMAP 优先策略

### 思路 A：交叉校验

在 Pass 2 处理每个 alive inode 后，多走一步：
1. 已知 inode 的 extent (startblock, blockcount, file_off)
2. 查 RMAP: `owner=ino` 的所有记录
3. 对比，如果不一致 → 用 RMAP 重建 extent map（走 G1 路径）

**优点**：只在不一致时触发，不影响正常文件
**缺点**：每个 inode 多 1 次 RMAP 查询（500G FS 上累计开销大）

### 思路 B：始终走 RMAP

把 M9 G1 的"inode_already_recovered 跳过"逻辑反转：
- 总跑 G1 RMAP→BMBT 重建
- 在输出阶段 dedup：同 ino 优先保留 G1 版本（或同时输出两份让用户选）

**优点**：实现简单，不增加查询
**缺点**：对正常场景产生冗余文件

### 思路 C：只在干净 rm 后触发交叉校验

为不寻常状态加一个标志位：
- inode 的 di_lsn vs journal head LSN 差距大 → 标记为"可能过期"
- 这种情况触发交叉校验

**优点**：精准触发
**缺点**：判定 LSN "过期" 阈值难定

## 推荐：思路 A（交叉校验）

实现位置：`recover_inode.c::recover_inode_process` 后追加：

```c
if (ctx->flags & RECOV_FLAG_HAS_RMAPBT) {
    // 收集 RMAP 中 owner=ino 的所有记录
    rmap_segs = collect_rmap_for_ino(ctx, ino);

    // 对比 inode 的 extent map
    if (!extent_lists_match(ri->extents, rmap_segs)) {
        log("ino=%llu inode-vs-RMAP mismatch, using RMAP", ino);
        // 替换 ri->extents 为 RMAP 版本
        replace_extents_from_rmap(ri, rmap_segs);
        ri->del_tier = DEL_MEDIUM;  // 降级置信度
    }
}
```

需要 `collect_rmap_for_ino`：扫指定 AG（inode 所在 AG）的 RMAP，
按 owner 过滤，返回 (startblock, blockcount, fileoff) 数组。

## 验证用例

新增 M10 用例 `tc_M_A0_rmap_consistency.sh`：

1. mkfs 干净盘
2. dd if=/dev/urandom 写 1 个 4MB 文件，记 sha256
3. 用 xfs_db 直接修改 inode 的 bmbt_rec.l1，让 startblock 偏移 +0x180000
4. xfs_freeze + unfreeze 强制刷盘
5. umount
6. xfsrecover -q -r -s
7. 验证: 输出文件 sha256 与原始一致（用 RMAP 反查走 G1 路径）

## 风险

- 思路 A 在大盘上 RMAP 查询开销可能很大（O(N) 每 inode × N inodes = O(N²) ）
  → 缓解：先把整个 RMAP 加载成 hash table（owner → list of segments），O(1) 查询
- 替换 inode extent 后 di_size 可能与 RMAP 总块数不一致，需要保留较小者

## 相关代码

- `db/recover_inode.c::recover_inode_process` — 触发点
- `db/recover_repair.c::recover_repair_rmap_to_bmbt` — G1 现有实现，可参考
- `db/recover_rmap.c::walk_rmap_tree` — RMAP 遍历

## 待续

- vdb3 发现的现象是否在真实生产场景常见？需要更多 dirty FS 数据点
- 思路 A 与 M5 journal DEXT 路径的优先级关系：journal 取最新 vs RMAP 取持久化的，谁更靠谱？
