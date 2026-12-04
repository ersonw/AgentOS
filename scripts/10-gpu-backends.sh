#!/bin/bash
# 10-gpu-backends.sh — 编 GPU 后端（CUDA / HIP / Vulkan），塞进 payload 的 lib/backends/
#
# 为什么是脚本而不是 CI 步骤：GitHub 托管 runner 没有 GPU，也没有 nvcc/hipcc/glslc，
# 编出来的东西无法验证能否真跑，所以只在有对应工具链的机器上跑这个脚本；CI 只发 CPU 版。
#
# 用法：
#   bash scripts/10-gpu-backends.sh                 # 有谁编谁，没有就跳过
#   BACKENDS="cuda vulkan" bash scripts/10-gpu-backends.sh
#   CUDA_ARCH=75 bash scripts/10-gpu-backends.sh    # 指定 compute capability（默认 native）
#   AMDGPU_TARGETS=gfx1100 bash scripts/10-gpu-backends.sh
#
# 产物：build/payload/lib/backends/<cuda|hip|vulkan>/libggml-*.so
#      init 会读 manifest.json 的 require 字段决定要不要换后端（见 src/engine.c:engine_backend_path）
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$(pwd)
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
SRC=${LLAMA_SRC:-$AGO_ROOT/llama.cpp}
OUT=${PAYLOAD:-$ROOT/build/payload}
BUILD_ROOT=${BUILD_ROOT:-/tmp/agentos-gpu}
BACKENDS=${BACKENDS:-"cuda hip vulkan"}
# 发行版对老卡也要能跑：默认按本机算力 native，可用 CUDA_ARCH 覆盖成多值（如 "75;86;89"）
CUDA_ARCH=${CUDA_ARCH:-native}
AMDGPU_TARGETS=${AMDGPU_TARGETS:-gfx1100}

mkdir -p "$OUT/lib/backends" "$BUILD_ROOT"

say() { echo "[10-gpu] $*"; }

need() { command -v "$1" >/dev/null 2>&1; }

build_backend() {
    local name=$1; shift
    local dir="$BUILD_ROOT/$name"
    say "$name: cmake 配置 → $dir"
    cmake -S "$SRC" -B "$dir" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON \
          -DGGML_NATIVE=OFF -DLLAMA_CURL=OFF -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=OFF \
          "$@" > "$BUILD_ROOT/$name.cmake.log" 2>&1 || {
        say "$name: 配置失败，详见 $BUILD_ROOT/$name.cmake.log"; tail -5 "$BUILD_ROOT/$name.cmake.log"; return 1; }
    # 后端库随 ggml 目标一起出，不编 server（payload 里的 server 是 CPU 版，运行时只加载后端 so）
    cmake --build "$dir" -j "$(nproc)" --target ggml > /dev/null 2>&1 || {
        say "$name: 构建失败"; return 1; }
    local so
    so=$(find "$dir" -maxdepth 3 -name "libggml-$name*.so*" -type f | sort | head -1)
    [ -n "$so" ] || { say "$name: 没找到 libggml-$name*.so"; return 1; }
    mkdir -p "$OUT/lib/backends/$name"
    cp -f "$so" "$OUT/lib/backends/$name/"
    patchelf --set-rpath '$ORIGIN' "$OUT/lib/backends/$name/$(basename "$so")" 2>/dev/null || true
    say "$name: 产出 $(basename "$so") $(( $(stat -c%s "$OUT/lib/backends/$name/$(basename "$so")") / 1048576 )) MiB"
}

built=()

# --- CUDA（N 卡） ---
case " $BACKENDS " in *" cuda "*)
    if need nvcc; then
        say "cuda: nvcc $(nvcc --version | awk '/release/{print $5}') · arch=$CUDA_ARCH"
        build_backend cuda -DGGML_CUDA=ON -DCMAKE_CUDA_ARCHITECTURES="$CUDA_ARCH" && built+=(cuda)
    else
        say "cuda: 跳过（无 nvcc，装 CUDA toolkit 后再跑）"
    fi ;;
esac

# --- HIP / ROCm（A 卡） ---
case " $BACKENDS " in *" hip "*)
    if need hipcc; then
        say "hip: hipcc $(hipcc --version 2>/dev/null | grep -m1 -o 'HIP version:.*' || echo present) · targets=$AMDGPU_TARGETS"
        build_backend hip -DGGML_HIP=ON -DCMAKE_HIP_COMPILER="$(command -v hipcc)" \
                          -DAMDGPU_TARGETS="$AMDGPU_TARGETS" && built+=(hip)
    else
        say "hip: 跳过（无 hipcc）"
    fi ;;
esac

# --- Vulkan（AMD/Intel/老 N 卡通吃，最稳的兜底） ---
case " $BACKENDS " in *" vulkan "*)
    if need glslc; then
        build_backend vulkan -DGGML_VULKAN=ON && built+=(vulkan)
    else
        say "vulkan: 跳过（无 glslc，装 glslc/glslang-tools 后再跑）"
    fi ;;
esac

if [ ${#built[@]} -eq 0 ]; then
    say "本次没有编出任何 GPU 后端（缺工具链）；payload 仍是纯 CPU 版，可正常开机"
    exit 0
fi

# --- 更新 manifest：只写真实产出的变体，require 用可被 init 检查的事实 ---
if command -v python3 >/dev/null; then
    python3 - "$OUT/lib/backends/manifest.json" "${built[@]}" <<'PY'
import json, sys
path, names = sys.argv[1], sys.argv[2:]
req = {"cuda": "/dev/nvidia0", "hip": "/sys/class/drm/card*/device/vendor 0x1002",
       "vulkan": "/dev/dri/renderD128"}
files = {"cuda": "libggml-cuda*.so", "hip": "libggml-hip*.so", "vulkan": "libggml-vulkan*.so"}
try:
    m = json.load(open(path))
except Exception:
    m = {"schema": 1, "variants": [], "engine": "llama-server /v1/chat/completions"}
have = {v["name"] for v in m["variants"]}
for n in names:
    if n not in have:
        m["variants"].append({"name": n, "require": req[n], "files": files[n]})
json.dump(m, open(path, "w"), indent=2, ensure_ascii=False)
print("[10-gpu] manifest 已加入:", ", ".join(names))
PY
fi

say "完成：${built[*]}。下一步用这个 payload 重跑 09 → 08 → 07，把后端带进镜像。"
