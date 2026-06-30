# 内部信息（团队内部，勿外发）

> 本文汇集服务器、设备、仓库等内部信息，供团队内部使用。公开发布前需脱敏。`README.md` 与其它主题文档不含这些内容。

## 服务器

历史上有两台测试服，文档中两套 IP 并存：

| 主机 | IP | 用途 | 备注 |
|---|---|---|---|
| 旧测试服 | `ubuntu@101.33.207.161` | M0–M9 里程碑 + 早期重构 | 早期文档（archive/）引用 |
| 新测试服 | `ubuntu@175.178.72.227`（root 登录） | 改进轮 R1–R14 + 召回率改进轮 R1–R3 + 真实数据恢复 | 当前主力 |

环境：Ubuntu 24.04.x LTS / kernel 6.8.0-117-generic / xfsprogs 6.6.0 / meson 1.3.2 / ninja 1.11.1 / lcov+gcov。
服务器**无法直连 git.woa.com**（403），源码由本地 rsync/scp 推送。

## 设备规划

### 旧服（101.33.207.161）
`vdb1=10G`（单元测试）· `vdb2=100G`（端到端）· `vdb3=500G`（大盘）· `vdb4=2T`（压力）· `vdb5=7.4T`（终极）。

### 新服（175.178.72.227）— 召回率改进轮 R1–R3 真实数据集
| 设备 | 大小 | 角色 |
|---|---|---|
| `/dev/vdb1` | 50G ext4 | **原始数据（只读基准，勿动）** |
| `/dev/vde` | 100G xfs | 被删除数据的恢复源（只读，只 carve） |
| `/dev/vdc1` | 500G xfs | 恢复输出目标（挂载于 `/data3`） |

工作目录 `/data3/xfsrecover/`：`baseline/ round1/ round2/ round3/`（各轮恢复输出）、`gt_hashes/`（vdb1 基准 sha256）、`rounds/*.json`（对比结果）。其它工具的产物在 `/data3/{baseline,u1..,hashes,results}`，互不干扰。

## 仓库

- 远端：`https://git.woa.com/zorrozou/xfs_recover.git`
- 改进分支：`recovery-improvements`（召回率改进轮 R1–R3，已 fast-forward 合入 master）
- 服务器构建目录：`/root/xfs_recover`（源码 + `build/db/xfsrecover`）

## 常用路径（旧服）

| 项目 | 路径 |
|---|---|
| 工作目录 | `/mnt/work/xfs_recover` |
| 二进制 | `/mnt/work/xfs_recover/build/db/xfsrecover` |
| 兼容符号链接 | `/mnt/work/xfs_recover/db/xfsrecover` → `../build/db/xfsrecover` |
| 测试脚本 | `/mnt/work/testfw/cases/M{0..9,11}/tc_*.sh` |
| 全量回归 | `bash /mnt/work/testfw/run_all.sh` |
| 日志 / 输出 | `/mnt/work/logs/` · `/mnt/work/recover_out/` |
| 各里程碑总结 | `/mnt/work/testfw/M{0..9}_DONE.md`（历史） |

## 同步流程

```bash
# 推源码到服务器（服务器不能直连 git.woa.com）
rsync -avz --exclude=.git --exclude=build ./ ubuntu@<host>:/mnt/work/xfs_recover/
# 干净构建
ssh ubuntu@<host> 'cd /mnt/work/xfs_recover && rm -rf build && meson setup build && meson compile -C build'
# 回归
ssh ubuntu@<host> 'bash /mnt/work/testfw/run_all.sh'
```
