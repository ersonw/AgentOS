#!/usr/bin/env bash
# build-check.sh — 干净环境下的源码编译基线
#
# 只依赖 build-essential；不依赖 /home/user/agentos 布局、模型、CustomBrowser
# 或 llama.cpp 产物。用来回答“换一台机器能不能先把 PID1 和用户态编出来”。
#
# 用法：
#   bash scripts/build-check.sh
#   AARCH64_CC=aarch64-linux-gnu-gcc bash scripts/build-check.sh
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
cd "$SRC"

echo "== 1/3 宿主架构编译 =="
make init
file build/agent-init-static

echo "== 2/3 动作 ABI / 审计链测试 =="
make abi

echo "== 3/3 PID1 冒烟 + arm64 交叉编译 =="
make test

AARCH64_CC=${AARCH64_CC:-aarch64-linux-gnu-gcc}
if command -v "$AARCH64_CC" >/dev/null 2>&1; then
    make BUILD=build-arm64 CC="$AARCH64_CC" init
    file build-arm64/agent-init-static | grep -q 'ARM aarch64' || {
        echo "arm64 产物架构不符"; exit 1; }
    echo "arm64 交叉编译通过：build-arm64/agent-init-static"
else
    echo "跳过 arm64：未找到 $AARCH64_CC"
fi

echo "构建检查全部通过。"
