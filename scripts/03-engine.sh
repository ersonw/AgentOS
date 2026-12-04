#!/usr/bin/env bash
# 03-engine.sh — 按「后端矩阵」构建推理引擎
#
# 目标不是编一份能跑，而是编一组能在任何机器上跑的库：
#   base    纯 SSE2 基线，老 CPU / TCG 虚拟机兜底
#   avx512  Sapphire Rapids / Zen4 以后的机器，最宽的那份
#   avx2    x86-64-v3，绝大多数 2013 年后的机器
#   vulkan  跨厂商 GPU（N 卡、A 卡、Intel 核显都走这一条）
#   cuda    N 卡专线（需要 nvcc）
#   hip     A 卡专线（需要 hipcc / ROCm）
#
# 用法：
#   bash scripts/03-engine.sh base|avx2|avx512|vulkan|cuda|hip [src_dir]
# 产物统一落到 $OUTDIR（默认 rootfs/opt/agentos/lib/backends/<variant>）。
set -euo pipefail

VAR=${1:-base}
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
SRC=${2:-$AGO_ROOT/llama.cpp}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUTDIR=${OUTDIR:-$AGO_ROOT/rootfs/opt/agentos/lib/backends}

case "$VAR" in
  # 基线必须真的"基线"：GGML_BMI2 默认 ON，会往 ggml_graph_plan 里塞 shlx/bzhi，
  # 没有 BMI2 的 CPU（Nehalem/Westmere/Atom/Bulldozer 那一代）与所有 TCG 模拟的 qemu64
  # 跑起来第一条就是 SIGILL —— 第五十四轮实测：qemu-user -cpu qemu64 起引擎，
  # "initializing ..." 之后 shlx 直接 #UD；基线库里查出 249 条 BMI1/BMI2。
  base)   FLAGS=(-DGGML_NATIVE=OFF -DGGML_AVX=OFF -DGGML_AVX2=OFF -DGGML_AVX512=OFF
                 -DGGML_FMA=OFF -DGGML_F16C=OFF -DGGML_SSE42=OFF -DGGML_BMI2=OFF
                 -DGGML_AVX_VNNI=OFF -DGGML_AVX512_VBMI=OFF -DGGML_AVX512_VNNI=OFF
                 -DGGML_AVX512_BF16=OFF) ;;
  avx2)   FLAGS=(-DGGML_NATIVE=OFF -DGGML_AVX=ON -DGGML_AVX2=ON -DGGML_FMA=ON -DGGML_F16C=ON) ;;
  avx512) FLAGS=(-DGGML_NATIVE=OFF -DGGML_AVX=ON -DGGML_AVX2=ON -DGGML_AVX512=ON
                 -DGGML_FMA=ON -DGGML_F16C=ON) ;;
  vulkan) FLAGS=(-DGGML_VULKAN=ON -DGGML_NATIVE=OFF -DGGML_AVX2=ON -DGGML_FMA=ON -DGGML_F16C=ON) ;;
  cuda)   FLAGS=(-DGGML_CUDA=ON -DGGML_NATIVE=OFF) ;;
  hip)    FLAGS=(-DGGML_HIP=ON -DGGML_NATIVE=OFF
                 -DCMAKE_C_COMPILER=hipcc -DCMAKE_CXX_COMPILER=hipcc) ;;
  *) echo "未知变体: $VAR（可选 base/avx2/avx512/vulkan/cuda/hip）"; exit 1 ;;
esac

# 工具链自检：缺什么就明确报出来，绝不悄悄编出一份残废的
need() { command -v "$1" >/dev/null 2>&1 || { echo "缺少 $1，$VAR 变体无法构建"; exit 2; }; }
case "$VAR" in
  vulkan) need glslc; need cmake ;;
  cuda)   need nvcc ;;
  hip)    need hipcc ;;
esac

BUILD="$SRC/build-$VAR"
echo "[$VAR] cmake -> $BUILD"
cmake -S "$SRC" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release \
      -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_SERVER=ON -DLLAMA_CURL=ON \
      "${FLAGS[@]}" > "/tmp/cmake-$VAR.log" 2>&1
cmake --build "$BUILD" -j"$(nproc)" --target llama-server llama-cli > "/tmp/build-$VAR.log" 2>&1

DEST="$OUTDIR/$VAR"
mkdir -p "$DEST"
cp -a "$BUILD"/bin/llama-server "$BUILD"/bin/llama-cli "$DEST"/ 2>/dev/null || true
cp -a "$BUILD"/bin/*.so* "$DEST"/ 2>/dev/null || true

# 记下这份后端能提供什么，install 时写进 manifest 供 PID1 选择
{
  echo "{"
  echo "  \"variant\": \"$VAR\","
  echo "  \"built\": \"$(date -Iseconds)\","
  echo "  \"isa\": \"$(grep -m1 'flags' /proc/cpuinfo | cut -c1-40)\","
  echo "  \"ggml_backends\": $(ls "$DEST" | grep -c '^libggml-' || true),"
  echo "  \"files\": ["
  ls -1 "$DEST" | sed 's/.*/    "&",/' | sed '$ s/,$//'
  echo "  ]"
  echo "}"
} > "$DEST/manifest.json"

echo "[$VAR] 完成 -> $DEST"
du -sh "$DEST"
