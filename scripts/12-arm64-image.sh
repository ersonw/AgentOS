#!/usr/bin/env bash
# 12-arm64-image.sh — 用交叉编译产物造 ARM64 的 p2（squashfs 真根）+ 引导 initrd
#
# 输入（全部真实文件，缺哪个就报哪个，不做兜底猜测）：
#   /home/user/agentos/arm64/k/boot/vmlinuz-6.1.0-50-arm64       Debian arm64 内核（Image 形态）
#   /home/user/agentos/arm64/k/lib/modules/6.1.0-50-arm64        同名内核的完整模块树
#   /home/user/agentos/arm64/bb/bin/busybox                      静态 aarch64 busybox
#   build-arm64/agent-init-static                                make init CC=aarch64-linux-gnu-gcc
#   llama.cpp/build-arm64/bin                                    cmake 交叉编译的 llama-server + .so
# 产出：
#   build/install-arm64/p2.img                                   squashfs 根（按 1MB 对齐，安装器可直接写）
#   build/install-arm64/initramfs-root.cpio.zst                  引导 initrd（模块按 modules.dep 闭合）
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO=/home/user/agentos/arm64
KREL=${KREL:-6.1.0-50-arm64}
PAYLOAD=${PAYLOAD:-/tmp/ago-payload-arm64}
OUTDIR=${OUTDIR:-$SRC/build/install-arm64}
SYSROOT=${SYSROOT:-/usr/aarch64-linux-gnu}
LLBUILD=${LLBUILD:-/home/user/agentos/llama.cpp/build-arm64}

for f in "$AGO/k/boot/vmlinuz-$KREL" "$AGO/bb/bin/busybox" "$SRC/build-arm64/agent-init-static" "$LLBUILD/bin/llama-server"; do
  [ -e "$f" ] || { echo "缺 $f"; exit 1; }
done
file "$AGO/bb/bin/busybox" | grep -q aarch64 || { echo "busybox 不是 aarch64"; exit 1; }
file "$SRC/build-arm64/agent-init-static" | grep -q aarch64 || { echo "agent-init 不是 aarch64"; exit 1; }
file "$LLBUILD/bin/llama-server" | grep -q aarch64 || { echo "llama-server 不是 aarch64"; exit 1; }

echo "[1/3] 交叉 payload"
rm -rf "$PAYLOAD"; mkdir -p "$PAYLOAD"/{bin,share,lib/backends}
cp -a "$LLBUILD/bin/." "$PAYLOAD/bin/"

# CPU 变体后端（第五十七轮）：x86 有 avx2/avx512，arm64 侧 NEON 是基线、SVE 才是真变体。
# PID1 的 dir_has_backend() 要求目录里"至少 2 个库、且是本机架构的 ELF"，
# 所以每个目录都同时放 libggml-cpu* 与 libggml-base*。
LLSVE=${LLSVE:-/home/user/agentos/llama.cpp/build-arm64-sve/bin}
for pair in "base:$LLBUILD/bin" "sve:$LLSVE"; do
  name=${pair%%:*}; dir=${pair#*:}
  [ -f "$dir/libggml-cpu.so.1.1.1" ] || { echo "!! 缺 $dir/libggml-cpu.so.1.1.1，跳过 $name"; continue; }
  mkdir -p "$PAYLOAD/lib/backends/$name"
  cp -a "$dir"/libggml-cpu.so* "$dir"/libggml-base.so* "$PAYLOAD/lib/backends/$name"/ 2>/dev/null || true
  for f in "$PAYLOAD/lib/backends/$name"/*.so*; do
    patchelf --set-rpath '$ORIGIN' "$f" 2>/dev/null || true
  done
  echo "  变体 $name: $(ls -1 "$PAYLOAD/lib/backends/$name" | wc -l) 个库，cpu=$(stat -c%s "$PAYLOAD/lib/backends/$name/libggml-cpu.so.1.1.1") B"
done
# 引擎的 .so 必须在同目录（llama-server 的 rpath 是 $ORIGIN）
cp -a "$SRC/font/latin8x16.fnt" "$SRC/font/cjk16.fnt" "$SRC/font/pinyin.tsv" "$SRC/font/charfreq.tsv" "$PAYLOAD/share/" 2>/dev/null || true
# 自身命令 skill 与 x86 同一份，不能只给 x86 装：arm64 的 /skill show agentos 也要能读。
mkdir -p "$PAYLOAD/share/skills"
cp -a "$SRC/skills/." "$PAYLOAD/share/skills/"
echo "  skills: $(ls -1 "$PAYLOAD/share/skills" | wc -l) 个"

# HTTPS 下载工具（aarch64）：/model add hf/ms 真机下载必须走 TLS。
# 之前 arm64 payload 没有这一步，镜像里 /opt/agentos/bin/curl 不存在，cmd_pull 退到
# 只支持 http:// 的内置客户端，HF 的 https 直链 0 秒失败（E290 实跑证据）。
# 缺静态 curl 就直接失败，不能再静默产出“没有 https 下载能力”的 arm64 镜像。
CURL_SRC=${CURL_SRC:-$SRC/vendor/bin/curl-aarch64}
if [ ! -x "$CURL_SRC" ]; then
  echo "!! 缺 $CURL_SRC，arm64 的 /model add https 下载不可用，拒绝出镜像" >&2
  exit 1
fi
file "$CURL_SRC" | grep -q aarch64 || { echo "!! $CURL_SRC 不是 aarch64"; exit 1; }
install -m 755 "$CURL_SRC" "$PAYLOAD/bin/curl"
install -m 644 "$SRC/vendor/ca-certificates.crt" "$PAYLOAD/share/ca-certificates.crt"
echo "  curl: $(file -b "$PAYLOAD/bin/curl" | cut -d, -f1-2)（$(stat -c%s "$PAYLOAD/bin/curl") B）"

# SSH 登录 TUI（aarch64）：与 x86 同一个 agentos-tui 源，静态交叉编译。
TUI_SRC="$SRC/build-arm64/agentos-tui-static"
if [ -x "$TUI_SRC" ]; then
  file "$TUI_SRC" | grep -q aarch64 || { echo "!! $TUI_SRC 不是 aarch64"; exit 1; }
  install -m 755 "$TUI_SRC" "$PAYLOAD/bin/agentos-tui"
  echo "  tui: agentos-tui $(stat -c%s "$PAYLOAD/bin/agentos-tui") B"
else
  echo "!! 缺 $TUI_SRC（先交叉编 agentos-tui）" >&2
fi

# SFTP 子系统（aarch64）：dropbear 编译期固定 /usr/libexec/sftp-server，与 x86 同一缺陷。
# sftp-server 来自 Ubuntu ports 的 openssh-sftp-server:arm64；它依赖 libcrypto.so.3 与 libc.so.6。
# 执行子系统不继承 init 的 LD_LIBRARY_PATH，统一用绝对 rpath 指向 /opt/agentos/bin。
SFTP_SERVER_SRC=${SFTP_SERVER_SRC:-/home/user/agentos/arm64/sftp/sftp-server}
SFTP_LIBCRYPTO=${SFTP_LIBCRYPTO:-/home/user/agentos/arm64/libssl/libcrypto.so.3}
SFTP_LIBC=${SFTP_LIBC:-/home/user/agentos/arm64/libssl/libc.so.6}
for f in "$SFTP_SERVER_SRC" "$SFTP_LIBCRYPTO" "$SFTP_LIBC"; do
  [ -f "$f" ] || { echo "!! 缺 arm64 SFTP 依赖 $f" >&2; exit 1; }
  file "$f" | grep -q aarch64 || { echo "!! $f 不是 aarch64" >&2; exit 1; }
done
mkdir -p "$PAYLOAD/bin"
install -m 755 "$SFTP_SERVER_SRC" "$PAYLOAD/bin/sftp-server"
install -m 755 "$SFTP_LIBCRYPTO" "$PAYLOAD/bin/libcrypto.so.3"
install -m 644 "$SFTP_LIBC" "$PAYLOAD/bin/libc.so.6"
patchelf --set-rpath '/opt/agentos/bin' "$PAYLOAD/bin/sftp-server"
echo "  sftp-server: $(stat -c%s "$PAYLOAD/bin/sftp-server") B，rpath=$(patchelf --print-rpath "$PAYLOAD/bin/sftp-server")"

# sshd（aarch64）：静态交叉编的 dropbear 服务端（带密码认证）+ 构建期主机密钥。
# 授权公钥不再预置；安装器把用户公钥写到目标盘 p1，首启复制到 /root/.ssh/authorized_keys。
# 09-rootfs-squashfs.sh 会把 bin/ 装到 /opt/agentos/bin、share/ 装到 /opt/agentos/share，
# 并写 /etc/passwd(root→/root)、/etc/shadow、/root/.ssh → /var/agent/ssh、/bin/{ssh,scp,dropbear} 软链。
SSH_SRV=${SSH_SRV:-/home/user/agentos/dropbear/build-arm64-srv/dropbear}
SSH_KEYDIR=${SSH_KEYDIR:-/home/user/agentos/keys}
if [ -f "$SSH_SRV" ] && [ -f "$SSH_KEYDIR/dropbear_ed25519_host_key" ]; then
  file "$SSH_SRV" | grep -q aarch64 || { echo "!! $SSH_SRV 不是 aarch64"; exit 1; }
  mkdir -p "$PAYLOAD/share/ssh"
  cp -a "$SSH_SRV" "$PAYLOAD/bin/dropbear"
  chmod 600 "$SSH_KEYDIR/dropbear_ed25519_host_key"
  cp -a "$SSH_KEYDIR/dropbear_ed25519_host_key" "$PAYLOAD/share/ssh/dropbear_ed25519_host_key"
  echo "  sshd: dropbear $(stat -c%s "$PAYLOAD/bin/dropbear") B + hostkey $(stat -c%s "$PAYLOAD/share/ssh/dropbear_ed25519_host_key") B（授权公钥安装时注入）"
else
  echo "!! 没有 aarch64 sshd 或主机密钥（$SSH_SRV），arm64 镜像将无法 SSH 登入" >&2
fi

# e2fsprogs（aarch64）：数据分区 p3 首次格式化要 mke2fs。宿主 /usr/sbin/mke2fs 是 x86-64，
# 直接拷进来 guest 会 rc=127（实测：装机后首启 p3 只回退到内存审计）→ 用 15 脚本取的 arm64 包。
# .so 放 payload/lib（09 会装到 /opt/agentos/lib），二进制的 rpath 已是 $ORIGIN/../lib。
E2FS=${E2FS:-/home/user/agentos/arm64/e2fs}
if [ -x "$E2FS/sbin/mke2fs" ]; then
  mkdir -p "$PAYLOAD/sbin" "$PAYLOAD/lib"
  cp -a "$E2FS/sbin/." "$PAYLOAD/sbin/"
  cp -a "$E2FS/lib/." "$PAYLOAD/lib/"
  file "$PAYLOAD/sbin/mke2fs" | grep -q aarch64 || { echo "!! mke2fs 不是 aarch64"; exit 1; }
  echo "  e2fs: mke2fs $(stat -c%s "$PAYLOAD/sbin/mke2fs") B + resize2fs $(stat -c%s "$PAYLOAD/sbin/resize2fs") B + $(ls -1 "$PAYLOAD/lib" | wc -l) 个 .so"
else
  echo "!! 没有 arm64 e2fsprogs（$E2FS/sbin/mke2fs），p3 数据分区将无法格式化（先跑 scripts/15-arm64-e2fs.sh）" >&2
fi

# 客户端（dbclient/scp 改名成 ssh/scp，远端执行要用）
CLIBUILD=${CLIBUILD:-/home/user/agentos/dropbear/build-arm64-srv}
if [ -f "$CLIBUILD/dbclient" ] && [ -f "$CLIBUILD/scp" ]; then
  for f in dbclient scp; do file "$CLIBUILD/$f" | grep -q aarch64 || { echo "!! $f 不是 aarch64"; exit 1; }; done
  cp -a "$CLIBUILD/dbclient" "$PAYLOAD/bin/ssh"
  cp -a "$CLIBUILD/scp" "$PAYLOAD/bin/scp"
  echo "  ssh/scp 客户端：$(stat -c%s "$PAYLOAD/bin/ssh") B / $(stat -c%s "$PAYLOAD/bin/scp" 2>/dev/null || echo 0) B"
fi
ls "$PAYLOAD/bin" | head -5
du -sh "$PAYLOAD"

# 浏览器本体与 arm64 系统运行时：11b 从用户上传的 arm64 .run 铺 payload/custombrowser；
# 11c 从真实 arm64 Ubuntu rootfs 收 GTK/X11/NSS/Xvfb 闭包。两者缺一都不出 p2。
OUT="$PAYLOAD" AGENTOS_ARCH=aarch64 bash "$SRC/scripts/11b-custombrowser-full.sh"
OUT="$PAYLOAD" ARM64_SYSROOT="${ARM64_SYSROOT:-/home/user/agentos/arm64-base}" \
  bash "$SRC/scripts/11c-arm64-browser-deps.sh"

echo "[2/3] squashfs 根（p2）"
PAYLOAD="$PAYLOAD" SYSROOT="$SYSROOT" EXTRA_LIB="${ARM64_SYSROOT:-/home/user/agentos/arm64-base}/usr/lib/aarch64-linux-gnu" AGENTOS_ARCH=aarch64 \
AGENT_INIT="$SRC/build-arm64/agent-init-static" BB="$AGO/bb/bin/busybox" \
ROOT=/tmp/ago-root-arm64 OUT="$OUTDIR/p2.img" bash "$SRC/scripts/09-rootfs-squashfs.sh"

echo "[3/3] 引导 initrd"
EXPECT_ARCH=aarch64 KREL="$KREL" KMOD="$AGO/k/lib/modules" \
KMOD_WANT="$SRC/scripts/kmod-want-arm64.txt" PAYLOAD="$PAYLOAD" \
AGENT_INIT="$SRC/build-arm64/agent-init-static" BB="$AGO/bb/bin/busybox" \
FW=/nonexistent TINY=/tmp/ago-initrd-arm64 OUT="$OUTDIR/initramfs-root.cpio.zst" \
bash "$SRC/scripts/05c-root-initrd.sh"

ls -lh "$OUTDIR" | tail -3

echo "[4/4] UEFI 盘（GPT: ESP + squashfs，直接可 -drive 启动）"
OUT="$OUTDIR" KREL="$KREL" bash "$SRC/scripts/13-arm64-uefi-disk.sh"
