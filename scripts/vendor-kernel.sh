#!/usr/bin/env bash
# vendor-kernel.sh — 从本机 rootfs 与 initrd 里抽出 CI 构建真正需要的内核子集
#
# vendor/ 进仓库（~19MB）：vmlinuz + 51 个 .ko + modules.dep + 静态 busybox。
# 若改了 05c 的 want 列表，重跑一次本脚本并提交 vendor/ 的变化。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO=${AGO_ROOT:-/home/user/agentos}
KREL=${KREL:-6.1.0-50-amd64}
INITRD=${INITRD:-$(ls $SRC/build/install/initramfs-root.cpio.zst 2>/dev/null || echo $SRC/build/install/initramfs-root.cpio.gz)}

[ -f "$INITRD" ] || { echo "缺 $INITRD（先跑 05c-root-initrd.sh）"; exit 1; }
rm -rf "$SRC/vendor/kernel"; mkdir -p "$SRC/vendor/kernel"
# 05c 打出来的路径带 "./" 前缀，两种写法都要匹配，否则静默抽不到模块
( cd "$SRC/vendor/kernel" && zcat "$INITRD" | cpio -idm --quiet './lib/modules/*' 'lib/modules/*' )
cp -f "$AGO/rootfs/boot/vmlinuz-$KREL" "$SRC/vendor/kernel/"
install -m 755 "$AGO/busybox-static" "$SRC/vendor/kernel/busybox"
du -sh "$SRC/vendor/kernel"
