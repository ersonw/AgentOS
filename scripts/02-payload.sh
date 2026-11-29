#!/bin/bash
# 02-payload.sh — 把 AgentOS 自身装进 rootfs
#
# 装什么：agent-init（PID1）、位图字体、拼音表、llama-cli + libggml-*.so、TUI 共享库
# 装到哪：/opt/agentos/{bin,share}
set -euo pipefail

ROOTFS=${ROOTFS:-/home/user/agentos/rootfs}
HERE=$(cd "$(dirname "$0")/.." && pwd)
ENGINE_DIR=${ENGINE_DIR:-/home/user/agentos/llama.cpp/build/bin}

sudo mkdir -p "$ROOTFS/opt/agentos/bin" "$ROOTFS/opt/agentos/share"

# 1) PID1
sudo cp "$HERE/build/agent-init" "$ROOTFS/opt/agentos/bin/agent-init"
sudo chmod 755 "$ROOTFS/opt/agentos/bin/agent-init"

# 2) 字体 + 输入法表
sudo cp "$HERE/font/latin8x16.fnt" "$HERE/font/cjk16.fnt" "$HERE/font/pinyin.tsv" \
        "$ROOTFS/opt/agentos/share/"

# 3) 引擎（含动态后端 so）
if [ -d "$ENGINE_DIR" ]; then
  sudo cp -a "$ENGINE_DIR"/. "$ROOTFS/opt/agentos/bin/"
  # 后端搜索路径写进默认 env
  echo 'export GGML_BACKEND_PATH=/opt/agentos/bin' | sudo tee -a "$ROOTFS/etc/profile" >/dev/null
  echo 'export LD_LIBRARY_PATH=/opt/agentos/bin:$LD_LIBRARY_PATH' | sudo tee -a "$ROOTFS/etc/profile" >/dev/null
else
  echo "WARN: engine dir $ENGINE_DIR 不存在，跳过引擎（agent-init 会报 no-backend）"
fi

# 4) 目录骨架（五分区里的三个挂点）
sudo mkdir -p "$ROOTFS/models" "$ROOTFS/var/agent"

# 5) 关掉所有不需要的服务面：无 sshd / 无 getty / 无 systemd 目标之外的拉起
sudo rm -f "$ROOTFS/lib/systemd/system/multi-user.target.wants/ssh.service" 2>/dev/null || true
sudo ln -sf /dev/null "$ROOTFS/etc/systemd/system/getty.target" 2>/dev/null || true
sudo ln -sf /dev/null "$ROOTFS/etc/systemd/system/sysinit.target" 2>/dev/null || true

echo "payload installed into $ROOTFS/opt/agentos"
du -sh "$ROOTFS/opt/agentos"
