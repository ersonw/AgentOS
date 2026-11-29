#!/usr/bin/env bash
# 05b-tiny-initramfs.sh — 极简可启动镜像：busybox + 引擎 + 模型 + agent-init
#
# 不复用 959MB 的 debootstrap rootfs，只装「跑得起来的那几十 MB」，
# 这样 M1 验收（加电 → agent-init → 真推理）不依赖任何磁盘挂载。
set -euo pipefail

AGO=/home/user/agentos
ENG=$AGO/rootfs/opt/agentos/bin
SRC=/home/user/Doubao/chats/38457241502714370/agentos
MODEL=${MODEL:-$AGO/models/qwen2.5-0.5b-instruct-q4_k_m.gguf}
TINY=/tmp/ago-tiny
OUT=${OUT:-$AGO/agentos-tiny.cpio.gz}

echo "[1/4] 取 busybox"
BB=$(command -v busybox || true)
if [ -z "$BB" ] || ! file "$BB" | grep -q "statically linked"; then
  sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq busybox-static >/dev/null
  BB=/bin/busybox
fi
file "$BB" | grep -q statically || { echo "busybox 不是静态链接"; exit 1; }

echo "[2/4] 搭骨架"
sudo rm -rf "$TINY"
sudo mkdir -p "$TINY"/{bin,dev,proc,sys,tmp,etc,opt/agentos/{bin,share},models}
sudo cp "$BB" "$TINY/bin/busybox"; sudo chmod 755 "$TINY/bin/busybox"
for a in sh ls cat mount umount mkdir ps dmesg insmod sleep echo; do
  sudo ln -sf /bin/busybox "$TINY/bin/$a"
done

echo "[3/4] 装引擎与界面资源"
sudo install -m 755 "$SRC/build/agent-init-static" "$TINY/opt/agentos/bin/agent-init"
sudo ln -sf /opt/agentos/bin/agent-init "$TINY/init"
sudo cp -a "$ENG"/llama-cli "$ENG"/lib*.so* "$TINY/opt/agentos/bin/" 2>/dev/null || true
sudo cp -a "$SRC/font"/*.fnt "$SRC/font"/pinyin.tsv "$TINY/opt/agentos/share/"
# glibc（llama-cli 是动态的，init 自己是静态的）
for so in $(sudo chroot "$AGO/rootfs" ldd /opt/agentos/bin/llama-cli 2>/dev/null | grep -oE '/[^ ()]+' | sort -u || true); do
  sudo mkdir -p "$TINY$(dirname "$so")"; sudo cp -aL "$AGO/rootfs$so" "$TINY$so" 2>/dev/null || true
done
sudo cp -aL "$AGO/rootfs/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2" "$TINY/lib/" 2>/dev/null || \
sudo cp -aL "$AGO/rootfs/lib64/ld-linux-x86-64.so.2" "$TINY/lib64/" 2>/dev/null || true

if [ -f "$MODEL" ]; then
  echo "[4/4] 塞模型 $(basename "$MODEL")"
  sudo cp "$MODEL" "$TINY/models/"
fi

( cd "$TINY" && sudo find . -print0 | cpio --null -o --format=newc 2>/dev/null | gzip -1 ) > "$OUT"
ls -lh "$OUT"; sudo du -sh "$TINY"
