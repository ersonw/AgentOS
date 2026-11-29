#!/bin/bash
# 05-initramfs.sh — 把 AgentOS 打成 initramfs（不依赖磁盘的启动验证）
#
# 用途：M1 验收「加电 → agent-init 就绪」；也用于救砖镜像。
set -euo pipefail

ROOTFS=${ROOTFS:-/home/user/agentos/rootfs}
OUT=${OUT:-/home/user/agentos/agentos-initrd.cpio.gz}
IR=/tmp/ago-ir

sudo rm -rf "$IR"; sudo mkdir -p "$IR"/{opt,lib,lib64,dev,proc,sys,etc,models}

# 1) 我们的东西
sudo cp -a "$ROOTFS/opt/agentos" "$IR/opt/"
sudo ln -sf /opt/agentos/bin/agent-init "$IR/init"

# 2) 递归解析动态库依赖（在 chroot 里做，保证拿到 bookworm 的那一套）
copy_deps() {
  local bin=$1 deps
  deps=$(sudo chroot "$ROOTFS" ldd "$bin" 2>/dev/null || true)   # 静态包会返回非 0，不算错
  echo "$deps" | grep -oE '/[^ ()]+' | sort -u | while read -r so; do
    local dst="$IR$so"
    if [ ! -e "$dst" ]; then
      sudo mkdir -p "$(dirname "$dst")"
      sudo cp -aL "$ROOTFS$so" "$dst" 2>/dev/null || true
    fi
  done || true      # 无依赖时 while 读不到行会返回 1，不能让它触发 set -e
}
for b in /opt/agentos/bin/agent-init /opt/agentos/bin/llama-cli /opt/agentos/bin/libllama.so.1; do
  [ -e "$ROOTFS$b" ] && copy_deps "$b"
done
# ld.so 必须显式带上（ldd 输出里通常不含）
sudo cp -aL "$ROOTFS/lib64/ld-linux-x86-64.so.2" "$IR/lib64/" 2>/dev/null || \
sudo cp -aL "$ROOTFS/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2" "$IR/lib/" 2>/dev/null || true

# 3) 打包
( cd "$IR" && sudo find . -print0 | cpio --null -o --format=newc 2>/dev/null | gzip -1 ) > "$OUT"
ls -lh "$OUT"
sudo du -sh "$IR"
