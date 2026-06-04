# XFS 误删除文件恢复工具

恢复 XFS 文件系统上已删除的文件。采用单次扫描多路分发架构（5-pass I/O + 7 通道处理）。

## 恢复通道

| 通道 | 类型 | 说明 |
|------|------|------|
| C1 | inode 恢复 | 遍历 inode B+tree，按删除置信度（5 级）分级，重建 extent 映射 |
| C2 | BMBT 恢复 | 识别空闲空间中的孤儿 BMBT 块，提取 extent 记录 |
| C3 | 目录恢复 | 识别孤儿目录块，提取文件名 → inode 映射用于关联 |
| C4 | 日志恢复 | 扫描 journal 环形缓冲区，提取 INODE/BUF/IUNLINK 记录 |
| C5 | RMAP 恢复 | 遍历 rmap btree，导出物理块 → owner 反向映射 |
| C6 | 文件雕刻 | 基于文件签名（PDF/PNG/ZIP 等）从未识别块中恢复 |
| C7 | 扩展属性 | 恢复 symlink 目标路径 + xattr 叶块 + remote xattr 值 |

## 输出结构

```
RECOVER/
├── files/           ← 恢复的数据文件
├── symlinks/        ← 符号链接目标路径
├── xattr/           ← 扩展属性条目
├── rmap_dump.txt    ← RMAP 反向映射导出
├── journal_scan.txt ← Journal 扫描结果
└── manifest.json    ← 统一恢复清单（含统计信息）
```

## 构建

### 依赖

```bash
# CentOS
yum install libtool libuuid libuuid-devel libblkid-devel

# Ubuntu
apt install libtool uuid-dev libblkid-dev
```

### 编译

```bash
make
# 可执行文件: db/xfsrecover
```

### 部署到服务器

```bash
rsync -avz ./ ubuntu@<host>:/mnt/work/xfs_recover/
ssh ubuntu@<host> 'cd /mnt/work/xfs_recover && make clean && make -j$(nproc)'
```

## 使用

```bash
sudo ./db/xfsrecover /dev/sdb1
```

执行完毕后，在当前目录的 `RECOVER/` 下即为恢复出的数据。

## 测试

测试脚本位于 `testfw/` 目录，通过向空闲空间注入合成的 XFS 块来验证各通道。

```bash
# C3: 目录块恢复测试
sudo bash testfw/tc3_dir.sh

# C6 + C7: 文件雕刻 + symlink/xattr 综合测试
sudo bash testfw/tc67_carve_attr.sh
```

测试日志输出到 `/mnt/work/logs/`，恢复输出到 `/mnt/work/recover_out/`。

## 架构

详见 `PLAN.md`（完整设计）和 `PROGRESS.md`（当前进展）。
