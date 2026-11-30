#!/usr/bin/env bash
# ci-inputs.sh — 把仓库内 vendor/ 的东西摆成脚本们期望的绝对路径布局
#
# 为什么要有这一步：05c/07/08 这些脚本默认内核在 /home/user/agentos/rootfs、
# busybox 在 /home/user/agentos/busybox-static（这是开发机的布局）。CI 里没有
# 这台"开发机"，所以由本脚本把 vendor/kernel 摆过去，脚本本身不用改。
#
# vendor/kernel 里是什么：vmlinuz + 51 个 .ko + modules.dep + 静态 busybox ——
# 就是 05c 生成 initrd 时真正用到的那个子集，不含核心 390MB 全套模块。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO=${AGO_ROOT:-/home/user/agentos}
KREL=${KREL:-6.1.0-50-amd64}

VENDOR=${VENDOR:-$SRC/vendor/kernel}
[ -d "$VENDOR/lib/modules/$KREL" ] || { echo "缺 $VENDOR（先跑 scripts/vendor-kernel.sh 或 vendor-kernel-arm64.sh）"; exit 1; }

mkdir -p "$AGO/rootfs/boot" "$AGO/rootfs/lib/modules" "$AGO/models"
chmod -R a+rX "$SRC/vendor" 2>/dev/null || true
SUDO=""; [ "$(id -u)" -eq 0 ] || SUDO="sudo"
$SUDO cp -f "$VENDOR/vmlinuz-$KREL" "$AGO/rootfs/boot/"
$SUDO chmod a+r "$AGO/rootfs/boot/vmlinuz-$KREL"
$SUDO rm -rf "$AGO/rootfs/lib/modules/$KREL"
$SUDO cp -a "$VENDOR/lib/modules/$KREL" "$AGO/rootfs/lib/modules/"
$SUDO install -m 755 "$VENDOR/busybox" "$AGO/busybox-static"
echo "ci-inputs: 内核 + $(find "$AGO/rootfs/lib/modules/$KREL" -name '*.ko' | wc -l) 个模块 + busybox 就位（$AGO）"
