#!/bin/bash
# 01-rootfs.sh — 生成 AgentOS 最小 rootfs（Debian bookworm minbase）
#
# 产物：$OUT/rootfs/   （约 300 MB）
# 之后由 02-payload.sh 拷贝 agent-init/字体/引擎，03-image.sh 打成磁盘镜像。
set -euo pipefail

SUITE=${SUITE:-bookworm}
MIRROR=${MIRROR:-http://deb.debian.org/debian}
OUT=${OUT:-/home/user/agentos}
ROOTFS=$OUT/rootfs

sudo rm -rf "$ROOTFS"
sudo debootstrap --variant=minbase \
  --include=ca-certificates,curl,libgomp1,libstdc++6 \
  "$SUITE" "$ROOTFS" "$MIRROR"

# 内核：与驱动强耦合，用发行版 LTS，不自编（ADR-6）
sudo mount -t proc none "$ROOTFS/proc" 2>/dev/null || true
sudo mount -t sysfs none "$ROOTFS/sys" 2>/dev/null || true
sudo DEBIAN_FRONTEND=noninteractive chroot "$ROOTFS" \
  apt-get install -y --no-install-recommends linux-image-amd64 initramfs-tools
sudo umount "$ROOTFS/sys" 2>/dev/null || true
sudo umount "$ROOTFS/proc" 2>/dev/null || true

echo "rootfs ready: $ROOTFS"
