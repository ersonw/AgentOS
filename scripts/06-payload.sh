#!/bin/bash
# 06-payload.sh — 把引擎、库、字体、后端组装成一份「可搬运的 payload」
#
# 产出目录布局（可直接是 /opt/agentos，也可以是镜像里的 /opt/agentos）：
#   payload/bin/llama-server, llama-cli          # 引擎
#   payload/bin/lib*.so*                          # 引擎依赖（RPATH=$ORIGIN）
#   payload/lib/backends/base/                    # 纯 v1 基线 CPU 后端（老 CPU 也能跑）
#   payload/lib/backends/avx2/  avx512/           # 更新的 ISA 后端（03-engine.sh 产）
#   payload/lib/backends/cuda|hip|vulkan/         # GPU 后端（有工具链时产）
#   payload/share/*.fnt, pinyin.tsv, charfreq.tsv # 字体与词表
#   payload/lib/backends/manifest.json            # 各变体说明
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$(pwd)
SRC=${SRC_ENGINE:-/home/user/agentos/llama.cpp/build-base/bin}
OUT=${1:-$ROOT/build/payload}

echo "== 组装 payload =="
# e2fsprogs：数据分区 p3 的「首次格式化」和「云主机扩容后原地长大」都要用到。
# 不能依赖目标机装没装 e2fsprogs，所以连库一起带进来（glibc 由 payload/bin 的库提供）。
E2SBIN=""
for c in /usr/sbin/mke2fs /usr/sbin/resize2fs; do [ -x "$c" ] && E2SBIN="$E2SBIN $c"; done
if [ -z "$E2SBIN" ]; then echo "!! 缺 mke2fs/resize2fs（apt install e2fsprogs），数据分区将无法创建/扩容"; fi
mkdir -p "$OUT/bin" "$OUT/lib/backends/base" "$OUT/share"
# AgentOS 自身命令的 skill：随 payload 分发到 /opt/agentos/share/skills，
# 首次 /skill show agentos 时由 apps.c 落到 /var/agent/skills/agentos.md。
if [ -d "$ROOT/skills" ]; then
    mkdir -p "$OUT/share/skills"
    cp -a "$ROOT"/skills/. "$OUT/share/skills/"
fi
# MCP 假服务端（scripts/mcp-mock.sh）跟着 payload 走：没有真 MCP 服务的机器上，
# /mcp add mock /opt/agentos/bin/mcp-mock 就能本地验协议链路（研发/诊断用，纯 sh，几十行）。
if [ -f "$(dirname "$0")/mcp-mock.sh" ]; then
    install -m 755 "$(dirname "$0")/mcp-mock.sh" "$OUT/bin/mcp-mock"
fi

# payload/bin 就是安装后的 /opt/agentos/bin，必须放最新 PID1，
# 否则 05b 先拷 payload 再装 init 的旧顺序会把新鲜二进制盖掉
SRC_BUILD="$(dirname "$0")/../build/agent-init-static"
if [ -x "$SRC_BUILD" ]; then install -m 755 "$SRC_BUILD" "$OUT/bin/agent-init"; else echo "缺 $SRC_BUILD（先 make init）"; exit 1; fi
# SSH 登录 shell：同一个 AgentOS 对话框的 ANSI 终端前端；非交互命令由它回退 /bin/sh。
if [ -x "$ROOT/build/agentos-tui-static" ]; then install -m 755 "$ROOT/build/agentos-tui-static" "$OUT/bin/agentos-tui"; else echo "缺 $ROOT/build/agentos-tui-static（先 make init）"; exit 1; fi

# 1) 引擎二进制与运行库（静态 libstdc++ 之外的部分）
for f in llama-server llama-cli; do
    [ -x "$SRC/$f" ] && cp -f "$SRC/$f" "$OUT/bin/"
done
shopt -s nullglob
for so in "$SRC"/lib*.so*; do cp -f "$so" "$OUT/bin/"; done
# 有些构建把库放在 ../lib
for so in "$SRC"/../lib/lib*.so*; do [ -e "$so" ] && cp -f "$so" "$OUT/bin/"; done
shopt -u nullglob

# 1b) 抹掉构建机的绝对 RUNPATH：里面写着 /home/user/agentos/llama.cpp/build-base/bin，
#     换到别的机器上这条路径不存在，一旦 LD_LIBRARY_PATH 漏了就会 ENOENT。
#     统一改成 $ORIGIN / $ORIGIN/../lib，payload 搬到哪都能自洽解析。
if command -v patchelf >/dev/null; then
    for f in "$OUT"/bin/llama-server "$OUT"/bin/llama-cli "$OUT"/bin/*.so*; do
        [ -e "$f" ] || continue
        patchelf --set-rpath '$ORIGIN' "$f" 2>/dev/null || true
    done
    echo "-- rpath: 已改为 \$ORIGIN（$(readelf -d "$OUT/bin/llama-server" | grep -c RUNPATH) 条）"
else
    echo "!! patchelf 缺失，RUNPATH 仍是构建机绝对路径（跨机器会挂）" >&2
fi

# 2) 基线后端单独一份：运行时按 CPUID 决定要不要换到更强的变体
for so in "$OUT/bin"/libggml-cpu*.so* "$OUT/bin"/libggml-base*.so*; do
    [ -e "$so" ] && cp -f "$so" "$OUT/lib/backends/base/"
done
cp -f "$OUT/bin/libggml.so"* "$OUT/lib/backends/base/" 2>/dev/null || true

# 2a) AVX2 / AVX-512 的 libggml-cpu：03-engine.sh 编好的变体，以前根本没进 payload，
#     于是 hw_pick_backend 在真机上永远落到 base（槽点：好 CPU 跑基线速度）。
#     每个变体目录自带一份，RPATH 一律 $ORIGIN，GGML_BACKEND_PATH 指过去就能独立解析。
pack_variant() {
    local name=$1 srcdir=$2
    local so="$srcdir/libggml-cpu.so.1.1.1"
    if [ ! -f "$so" ]; then echo "!! 缺 $so，跳过 $name 变体"; return 0; fi
    mkdir -p "$OUT/lib/backends/$name"
    cp -f "$srcdir"/libggml-cpu.so* "$OUT/lib/backends/$name"/
    for f in "$OUT/lib/backends/$name"/*.so*; do
        patchelf --set-rpath '$ORIGIN' "$f" 2>/dev/null || true
    done
    echo "-- 变体 $name: $(basename "$(readlink -f "$OUT/lib/backends/$name/libggml-cpu.so.1.1.1")") $(stat -c%s "$OUT/lib/backends/$name/libggml-cpu.so.1.1.1") B"
}
pack_variant avx2   "${VARIANT_AVX2:-/home/user/agentos/llama.cpp/build-avx2/bin}"
pack_variant avx512 "${VARIANT_AVX512:-/home/user/agentos/llama.cpp/build-avx512/bin}"
# arm64 侧：SVE 变体（第五十七轮）。NEON 是所有 arm64 的基线，所以没有单独的 neon 目录。
pack_variant sve    "${VARIANT_SVE:-/home/user/agentos/llama.cpp/build-arm64-sve/bin}"

# 2b) TLS 下载工具：https 上的 GGUF（HF 等）只能靠有 TLS 栈的客户端拉。
#     镜像自带的 busybox 1.30.1 wget 实测在 guest 里必 SIGSEGV（账本 E65），
#     这里 vendor 一份静态 musl curl（自带 OpenSSL），并附带 Mozilla CA 包。
# 架构决定用哪份静态 curl（x86_64 进仓库；aarch64 在 CI 里按需下载，不入库）
CURL_SRC=${CURL_SRC:-}
if [ -z "$CURL_SRC" ]; then
    case "$(uname -m)" in
      x86_64) CURL_SRC="$ROOT/vendor/bin/curl-amd64";;
      aarch64|arm64) CURL_SRC="$ROOT/vendor/bin/curl-aarch64";;
    esac
fi
if [ -x "$CURL_SRC" ]; then
    install -m 755 "$CURL_SRC" "$OUT/bin/curl"
    install -m 644 "$ROOT/vendor/ca-certificates.crt" "$OUT/share/ca-certificates.crt"
    echo "-- curl: $("$OUT/bin/curl" -V 2>/dev/null | sed -n '1p')"
else
    echo "!! 缺 $CURL_SRC，https 下载不可用" >&2
    exit 1
fi

# 2c) SSH 客户端：AgentOS 只有对话框，运维通道只能靠自己带（镜像里没有 openssh）。
#     dropbear 的 dbclient/scp 是静态 musl 版本，放进 bin 后 /sh ssh <host> 就能用。
#     二进制按宿主架构取；交叉场景（arm64 payload）由调用方用 SSH_BIN_DIR 指定。
SSH_BIN_DIR=${SSH_BIN_DIR:-/home/user/agentos/dropbear/build-x86}
if [ -x "$SSH_BIN_DIR/dbclient" ]; then
    install -m 755 "$SSH_BIN_DIR/dbclient" "$OUT/bin/ssh"
    [ -x "$SSH_BIN_DIR/scp" ] && install -m 755 "$SSH_BIN_DIR/scp" "$OUT/bin/scp"
    echo "-- ssh: $("$OUT/bin/ssh" -V 2>&1 | sed -n '1p')（$OUT/bin/ssh $(stat -c%s "$OUT/bin/ssh") B）"
else
    echo "!! 缺 $SSH_BIN_DIR/dbclient，远端登录不可用" >&2
fi

# 2d) SSH 服务端 + 主机密钥：客户端只能往外连，外面连不进来（第四十八轮账本里记的缺口）。
#     dropbear 服务端是静态的；主机密钥在构建期生成（squashfs 只读，运行时 -R 生成不了）。
#     授权公钥不再预置：安装器按用户输入/URL 注入到目标盘 p1，首启复制到
#     /root/.ssh/authorized_keys；预制的 raw/qcow2 里没有固定公钥。
SSH_KEYDIR=${SSH_KEYDIR:-/home/user/agentos/keys}
if [ -x "$SSH_BIN_DIR/dropbear" ]; then
    install -m 755 "$SSH_BIN_DIR/dropbear" "$OUT/bin/dropbear"
    mkdir -p "$OUT/share/ssh"
    rm -f "$OUT/share/ssh/authorized_keys"   # 旧构建残留也必须清掉，不能再把固定公钥带进镜像
    if [ -f "$SSH_KEYDIR/dropbear_ed25519_host_key" ]; then
        install -m 600 "$SSH_KEYDIR/dropbear_ed25519_host_key" "$OUT/share/ssh/dropbear_ed25519_host_key"
    else
        echo "!! 缺 $SSH_KEYDIR/dropbear_ed25519_host_key（dropbearkey -t ed25519 生成），sshd 起不来" >&2
    fi
    echo "-- sshd: dropbear $(stat -c%s "$OUT/bin/dropbear") B + hostkey $(stat -c%s "$OUT/share/ssh/dropbear_ed25519_host_key" 2>/dev/null || echo 0) B（授权公钥安装时注入）"
else
    echo "!! 缺 $SSH_BIN_DIR/dropbear（服务端），远端登录不可用" >&2
fi
# 2e) SFTP 子系统：dropbear 编译期把路径固定成 /usr/libexec/sftp-server。
#     缺它时 scp -s / sftp 会回显 “sh: /usr/libexec/sftp-server: not found”。
#     用宿主的 openssh-sftp-server（动态依赖 libcrypto.so.3，p2 的 /lib 已有）。
SFTP_SRC=${SFTP_SERVER_SRC:-/usr/lib/openssh/sftp-server}
if [ -x "$SFTP_SRC" ]; then
    install -m 755 "$SFTP_SRC" "$OUT/bin/sftp-server"
    echo "-- sftp: $(stat -c%s "$OUT/bin/sftp-server") B → /usr/libexec/sftp-server"
else
    echo "!! 缺 $SFTP_SRC（apt install openssh-sftp-server），SFTP/SCP 不可用；拒绝产出无声缺能力的镜像" >&2
    exit 1
fi

# 3) 字体与词表
cp -f "$ROOT"/font/*.fnt "$OUT/share/" 2>/dev/null || true
cp -f "$ROOT"/font/pinyin.tsv "$OUT/share/" 2>/dev/null || true
cp -f "$ROOT"/font/charfreq.tsv "$OUT/share/" 2>/dev/null || true

# 4) 清单：让 init 能凭事实判断哪个变体可用，而不是猜
cat > "$OUT/lib/backends/manifest.json" <<JSON
{
  "schema": 1,
  "variants": [
    {"name": "base",   "require": "x86-64-v1", "files": "libggml-cpu*.so"},
    {"name": "avx2",   "require": "avx2",      "files": "libggml-cpu*.so"},
    {"name": "avx512", "require": "avx512f",   "files": "libggml-cpu*.so"},
    {"name": "cuda",   "require": "/dev/nvidia0", "files": "libggml-cuda*.so"},
    {"name": "hip",    "require": "/sys drm vendor 0x1002", "files": "libggml-hip*.so"},
    {"name": "vulkan", "require": "/dev/dri/renderD128", "files": "libggml-vulkan*.so"}
  ],
  "engine": "llama-server /v1/chat/completions"
}
JSON

# 1c) e2fsprogs 进 payload/sbin，并补齐它们自己的 .so（只补 payload/bin 里还没有的）
mkdir -p "$OUT/sbin"
for c in mke2fs resize2fs; do
    src="/usr/sbin/$c"
    [ -x "$src" ] || { echo "!! 缺 $src"; continue; }
    cp -f "$src" "$OUT/sbin/$c"
    patchelf --set-rpath '$ORIGIN/../bin' "$OUT/sbin/$c" 2>/dev/null || true
    ldd "$src" 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i ~ /^\//) print $i}' | while read -r lib; do
        b=$(basename "$lib")
        [ -e "$OUT/bin/$b" ] || cp -f "$lib" "$OUT/bin/$b"
    done
done
ls -1 "$OUT/sbin" 2>/dev/null | tr '\n' ' '; echo

# 5) custombrowser / CEF 的系统运行时（X11/GTK/NSS/GBM + Xvfb/xauth）
# 第九十五轮 QEMU 实测：未收这些库时 `cefclient --help` 在 guest 里直接
# `error while loading shared libraries: libX11.so.6`，rc=127。
OUT="$OUT" bash "$(cd "$(dirname "$0")" && pwd)/11-browser-deps.sh"

# 5b) 用户上传的 CustomBrowser 本体：E298/E299 只有系统库、没有 /opt/agentos/custombrowser，
# 导致镜像里没有真正的浏览器。把 x64/arm64 包分别按当前架构铺进 payload。
OUT="$OUT" AGENTOS_ARCH="${AGENTOS_ARCH:-$(uname -m)}" bash "$(cd "$(dirname "$0")" && pwd)/11b-custombrowser-full.sh"

echo "-- payload: $(du -sh "$OUT" | cut -f1)  $(find "$OUT" -type f | wc -l) 个文件"
ls -1 "$OUT/bin" | sed -n '1,8p'
