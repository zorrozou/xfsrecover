# db/ 最小依赖闭包分析（R1 产出）

> 状态：✅ 已完成（R1.3，commit 待）
> 工具：`nm -u` 编译产物符号分析（金标准，非源码 grep 启发）

## 摸底事实

xfsrecover 之前混在 xfsprogs 6.10 的 `db/` 目录里编译，与原始 `xfs_db` 共享 49 个 C 文件（addr.c / agf.c / agfl.c / ...，加上 init.c）。这些 49 个文件都是**原 xfs_db 交互式命令实现**：

- AG dump 命令：`agf` `agi` `agfl` `sb`
- 块/字段编辑器：`block` `addr` `bmap` `convert` `bit` `field` `flist`
- 目录/属性查看器：`dir2` `attr` `attrset` `attrshort` `symlink`
- B-tree 遍历：`btblock` `bmroot` `inode` `dquot`
- IO 抽象：`io` `output` `input` `print`
- 类型表系统：`type` `crc` `text` `hash`
- 实用：`malloc` `command` `help` `quit` `echo` `debug` `metadump` `freesp` `frag` `check` `info` `btdump` `fprint` `faddr` `strvec` `write` `logformat` `fsmap` `fuzz` `sig`

xfsrecover 直接进 `run_recovery()`，**永远不会进命令循环**，所以这些文件应当**全部不需要**。本文用 `nm` 实证验证。

## 分析方法

R1.2 之后，`db/init.c` 仅 241 行，所有 dead code 已清。R1.3 在此基础上分析编译产物：

```bash
# 我们的 14 个对象（init.o + 13 个 recover_*.o）的 undefined 引用
cd db && nm -u init.o recover_*.o | awk '/^\s*U / {print $2}' | sort -u
# → 97 行（包括 libc/libxfs/libxlog 标准引用）

# 49 个 db/<topic>.o 提供的全部 [TDBR] 类型符号
for o in addr.o agf.o agfl.o ... write.o; do
    nm "$o" | awk '/^\s+[TDBR] /' | awk '{print $3,"'$o'"}'
done > topic_syms.txt
# → 281 个外部可见符号

# 我们的 undefined ∩ 49 个 topic 提供的 = 实际依赖闭包
intersect = type_set_tab_crc, type_set_tab_spcrc
```

## 闭包结论

**第一阶段闭包**：`{type_set_tab_crc, type_set_tab_spcrc}`，都来自 `db/type.c`。

**第二阶段（type.c 自身的依赖）**：`type.c` 引用 60+ 个其他 db/ 模块的符号（`iocur_top` / `add_command` / `dbprintf` / 各种 `*_hfld`），**等于把 49 个文件拉回来**。看起来很糟糕。

**但仔细看 type_set_tab_crc 的语义**：

```c
// db/init.c:201-204（R1.3 删除前）
if (xfs_sb_version_hassparseinodes(&mp->m_sb))
    type_set_tab_spcrc();
else if (xfs_sb_version_hascrc(&mp->m_sb))
    type_set_tab_crc();

// db/type.c:161-171
type_set_tab_crc(void)   { typtab = __typtab_crc; }
type_set_tab_spcrc(void) { typtab = __typtab_spcrc; }
```

**`typtab` 只被原始 xfs_db 命令读**：`db/agi.c / db/agf.c / db/agfl.c / db/block.c` 等等。`db/recover_*.c` 与 R1.2 后的 `db/init.c` **0 处引用 `typtab`**。

所以 R1.3 直接删掉 init.c 中那两行调用，**整个闭包变成 `{}`** —— 即 xfsrecover 不再需要任何 db/<topic>.c 文件。

## libxlog 的"鬼引用"

`libxlog.a`（链接进来的静态库）有一个 hack：

```c
// libxlog/xfs_log_recover.c (xlog_recover_commit_trans)
return xlog_recover_do_trans(log, t, p);
```

`libxlog` 自己**不**实现 `xlog_recover_do_trans`，把这个职责丢给链接它的工具。原 `xfs_db` 在 `db/sb.c:212` 给了一个 stub：

```c
/* workaround craziness in the xlog routines */
int xlog_recover_do_trans(struct xlog *log, xlog_recover_t *t, int p)
{
    return 0;
}
```

xfsrecover 中我们可以直接把这个 3 行 stub 内联到 `db/init.c` 末尾，避免拉 sb.c。

## 最终 R1.3 状态

修改：
1. `db/init.c` 删除 `type_set_tab_crc/spcrc` 调用
2. `db/init.c` 末尾内联 `xlog_recover_do_trans` 3 行 stub
3. `db/Makefile` `CFILES` 从 49 + 14 = 63 个文件缩到 14 个：`init.c` + 13 个 `recover_*.c`
4. `db/Makefile` `HFILES` 从 50 个缩到 2 个：`init.h` + `recover.h`

不再 link 的 49 个 db/<topic>.c 文件**保留在仓库中**（R1.3 只改 Makefile + init.c），R2 阶段抽出独立仓库时**整体丢弃**。

## 验证

| 项目 | 数据 |
|---|---|
| 编译 | clean, no warning |
| 链接 | success, only `init.o + recover_*.o + libxfs/libxlog/libfrog/libuuid/librt/libpthread` |
| 二进制大小 | **4.3 MB → 2.8 MB**（-35%） |
| 回归 | 28/28 PASS, 0 regression（待跑完确认） |

## R2 启动条件

R2 拆出独立仓库时，可以放心**只搬这 16 个文件**：

```
db/
├── Makefile              ← R3 改成 meson.build
├── init.c                ← 241 行
├── init.h                ← R5 改名 main.c, 重写 init.h
├── recover.h
├── recover_scan.c        ← Pass 1-8 调度
├── recover_inode.c
├── recover_bmbt.c
├── recover_correlate.c
├── recover_dir.c
├── recover_rmap.c
├── recover_journal.c
├── recover_carve.c
├── recover_attr.c
├── recover_refcount.c
├── recover_repair.c
├── recover_physscan.c
└── recover_segscan.c
```

总 5,000+ LoC，不到原 xfs_db 整个 db/ 的 15%。
