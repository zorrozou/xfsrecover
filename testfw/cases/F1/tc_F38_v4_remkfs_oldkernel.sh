#!/bin/bash
# TAG: reformat kernel
# tc_F38_v4_remkfs_oldkernel.sh — 4.15 内核（删除后保留 extent 列表）上的 V4 → V4 重格式化，
# 旧备份超级块幸存。需要 testfw/kernels 准备的内核（KERN_DIR，默认 ~/kern）和 qemu，没有则跳过。
set -u
K=${KERN_DIR:-$HOME/kern}
[ -f "$K/4.15.0-213/vmlinuz" ] && command -v qemu-system-x86_64 >/dev/null || { echo "SKIP: no kernel images"; exit 77; }
bash "$(dirname "$0")/../../kernels/v4_remkfs.sh" "${TOOL:?}" "$K" "${XFSR_BASE:-/tmp}/f38" 4.15.0-213 \
	&& echo "[f38] PASS" || { echo "[f38] FAIL"; exit 1; }
