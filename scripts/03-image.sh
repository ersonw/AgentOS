#!/bin/bash
# 03-image.sh — rootfs → 可启动磁盘镜像
#
# 一期（M1）：单分区 ext4 + 内核直接 -kernel 启动，验证"能开机进对话框"。
# 二期（M6）：换成五分区 GPT（ESP/ROOT-A/ROOT-B/DATA/MODELS）+ squashfs + GRUB。
set -euo pipefail

ROOTFS=${ROOTFS:-/home/user/agentos/rootfs}
IMG=${IMG:-/home/user/agentos/agentos-m1.img}
SIZE=${SIZE:-3G}

sudo rm -rf "$IMG" /tmp/ago-mnt
truncate -s "$SIZE" "$IMG"
sudo mkfs.ext4 -q -L AGENTOS "$IMG"
sudo mkdir -p /tmp/ago-mnt
sudo mount -o loop "$IMG" /tmp/ago-mnt
sudo rsync -aHAX --delete "$ROOTFS"/ /tmp/ago-mnt/
sudo sync
sudo umount /tmp/ago-mnt

echo "image: $IMG"
sudo du -sh "$IMG"
