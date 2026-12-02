#!/usr/bin/env bash
# 11-browser-deps.sh — 把 CEF/custombrowser 需要的系统运行时收进 payload
#
# 背景（第九十五轮实测）：AgentOS 根是只读 squashfs，只有 glibc/llama 的少量库。
# 把真实 custombrowser（CEF）放到数据盘，`/sh /var/agent/cef/cefclient --help`
# 在 QEMU 里 rc=127，第一行就是：
#   error while loading shared libraries: libX11.so.6: cannot open shared object file
# 这不是“命令没找到”，而是系统级 GTK/X11/NSS/GBM 依赖缺失。
#
# 本脚本按 ldd 的真实闭包收集 x86_64 宿主上 CEF 与 Xvfb 的依赖：
#   payload/lib/custombrowser/<SONAME>   动态库（不含 custombrowser 自带的 libcef/EGL/GLES）
#   payload/bin/{Xvfb,xauth,xvfb-run}    无桌面环境下 CEF 仍需的虚拟显示
#   payload/browser/xkb                   Xvfb 的键位数据
# 09-rootfs-squashfs.sh 会把它们分别装到 /opt/agentos、/usr/share/X11。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
CB=${CB_DIR:-/home/user/agentos/cb}
OUT=${OUT:-$SRC/build/payload}
CEF=${CEF_BIN:-$CB/cef/cefclient}
LIBDIR="$OUT/lib/custombrowser"

if [ "$(uname -m)" != x86_64 ]; then
    echo "11-browser-deps: 非 x86_64，跳过（arm64 的 custombrowser 运行时另行处理）"
    exit 0
fi
if [ ! -x "$CEF" ]; then
    echo "11-browser-deps: 没有 $CEF，跳过 custombrowser 系统依赖"
    exit 0
fi
if ! command -v Xvfb >/dev/null || ! command -v xauth >/dev/null || ! command -v xvfb-run >/dev/null; then
    echo "11-browser-deps: 宿主缺 Xvfb/xauth/xvfb-run，无法给 headless CEF 提供显示；跳过" >&2
    exit 0
fi

mkdir -p "$LIBDIR" "$OUT/bin" "$OUT/browser"
# 每次重跑先清空运行时库目录：ldd 输出带前导制表符，早期版本曾把 "\tlibX11.so.6"
# 当成文件名，必须保证目录里只有干净的 SONAME。
rm -rf "$LIBDIR"
mkdir -p "$LIBDIR"
copied=0

# ldd 输出里 "libfoo.so.6 => /path/libfoo.so.6.1"；按 SONAME 落盘，
# 这样下游 DT_NEEDED 的 libfoo.so.6 能直接在 LD_LIBRARY_PATH 里命中。
# custombrowser 自带的 $CB/cef/libcef.so、libEGL.so、libGLESv2.so 不复制：
# 它们在应用自己的目录里，由 CEF 的 $ORIGIN 解析，重复放进 payload 没有意义。
copy_deps() {
    local bin=$1
    ldd "$bin" 2>/dev/null | while IFS= read -r line; do
        case "$line" in
            *"=>"*) name=${line%% *}; name=$(printf '%s' "$name" | tr -d '[:space:]'); path=${line#*=> }; path=${path%% (*};;
            *) continue;;
        esac
        [ -n "$name" ] || continue
        case "$name" in
            linux-vdso*|ld-linux*) continue;;
            # 这些是根 squashfs 已有的 glibc/编译器运行时，绝不能因为 CEF 的 ldd
            # 被复制到 LD_LIBRARY_PATH 最前面：loader 会优先加载同目录的 libc，
            # 版本/加载器不匹配时整机所有动态程序都会受影响。
            libc.so.6|libm.so.6|libgcc_s.so.1|libstdc++.so.6) continue;;
        esac
        [ -e "$path" ] || continue
        case "$path" in
            "$CB"/cef/*) continue;;
        esac
        if [ ! -e "$LIBDIR/$name" ]; then
            cp -Lf "$path" "$LIBDIR/$name"
            chmod 755 "$LIBDIR/$name"
            copied=$((copied + 1))
        fi
    done
}

copy_deps "$CEF"
copy_deps "$(command -v Xvfb)"
copy_deps "$(command -v xauth)"
copy_deps "$(command -v xkbcomp)"

# NSS 的 softokn/freebl 是 libnss3 运行时 dlopen 的，不会出现在 ldd 闭包里；
# 真浏览器做 TLS 时会需要，按目录一并收进来（有就收，没有不硬造）。
if [ -d /usr/lib/x86_64-linux-gnu/nss ]; then
    find /usr/lib/x86_64-linux-gnu/nss -maxdepth 1 -type f -name '*.so*' | while read -r f; do
        cp -Lf "$f" "$LIBDIR/$(basename "$f")"
        chmod 755 "$LIBDIR/$(basename "$f")"
    done
fi

# 第九十九轮 QEMU 实测：CEF 的 NSS 会运行时 dlopen libsqlite3.so.0，
# 它不在 cefclient 的 ldd 闭包里。漏收时 Chrome 日志先是
# `Error initializing NSS ... libsqlite3.so.0: cannot open shared object file`，
# 随后 `FATAL:crypto/nss_util.cc` 触发 libcef.so 的 trap int3，CDP 9222 永远不响应。
# 按宿主 ldconfig 的真实路径收，不写死宿主路径；有则收，没有保持可诊断的缺失。
# `ldconfig -p | awk ... exit` 在 set -o pipefail 下会让 ldconfig 收 SIGPIPE，
# 整条 payload 构建以 RC=141 静默失败（实测复现）。先落临时文件，再对文件取第一行。
LDCONF_OUT=$(mktemp)
ldconfig -p > "$LDCONF_OUT" 2>/dev/null || true
SQLITE=$(awk '$1 == "libsqlite3.so.0" {print $NF; exit}' "$LDCONF_OUT")
rm -f "$LDCONF_OUT"
if [ -z "$SQLITE" ]; then
    SQLITE=$(find /usr/lib /lib -name 'libsqlite3.so.0*' -type f -print -quit 2>/dev/null)
fi
if [ -n "$SQLITE" ] && [ -e "$SQLITE" ]; then
    cp -Lf "$SQLITE" "$LIBDIR/libsqlite3.so.0"
    chmod 755 "$LIBDIR/libsqlite3.so.0"
    echo "11-browser-deps: 收 libsqlite3.so.0 -> $(basename "$SQLITE")"
else
    echo "11-browser-deps: !! 宿主找不到 libsqlite3.so.0（CEF NSS 会 FATAL）" >&2
    exit 1
fi

install -m 755 "$(command -v Xvfb)" "$OUT/bin/Xvfb"
install -m 755 "$(command -v xauth)" "$OUT/bin/xauth"
install -m 755 "$(command -v xvfb-run)" "$OUT/bin/xvfb-run"
# Xvfb 在启动虚拟键盘时按绝对路径 exec /usr/bin/xkbcomp；只把 xkb 数据带进
# /usr/share/X11/xkb 不够，缺 xkbcomp 会直接 Fatal server error、xvfb-run 返回 1。
# 09-rootfs-squashfs.sh 会把 /usr/bin/xkbcomp 软链到 /opt/agentos/bin/xkbcomp。
install -m 755 "$(command -v xkbcomp)" "$OUT/bin/xkbcomp"
# xvfb-run 用 mcookie 生成 Xauthority 的 MIT-MAGIC-COOKIE；BusyBox 没有这个 applet，
# 缺它时在 guest 里实测只报 `line 155: mcookie: not found`，Xvfb 根本不会启动。
if command -v mcookie >/dev/null; then
    install -m 755 "$(command -v mcookie)" "$OUT/bin/mcookie"
fi

# Xvfb 启动时读 /usr/share/X11/xkb；只读根里没有这个目录，不带走会在启动时
# 报 Could not load default keymap。4 MB，单独放 payload/browser。
if [ -d /usr/share/X11/xkb ]; then
    rm -rf "$OUT/browser/xkb"
    cp -a /usr/share/X11/xkb "$OUT/browser/xkb"
fi

# 第九十八轮 QEMU 实测：external 模式直接 exec cefclient 时，CEF 在
# x11::InitXlib() 里 trap int3；只加 Xvfb 仍不够，必须同时带 Chromium 的
# --headless=new --ozone-platform=headless。反过来只加 headless 也不行：
# cefclient 的 GTK 窗口在 DevTools 起来后仍报 "cannot open display" 退出。
# 两者同时具备才能从 /json/list 读回真实页面标题（CEF_PAGE_OK_97）。
# 生成一个可执行包装器，供 custombrowser 的 CUSTOMBROWSER_CEFCLIENT 使用。
cat > "$OUT/bin/agent-cefclient" <<'CEFWRAP'
#!/bin/sh
# AgentOS 的 CEF 启动包装：给 GTK 一个私有 Xvfb，同时强制 headless 渲染。
# 真实 CEF 路径优先取环境变量，默认是数据盘的 /var/agent/cb/cef/cefclient。
CEF=${AGENTOS_CEFCLIENT:-/var/agent/cb/cef/cefclient}
[ -x "$CEF" ] || { echo "agent-cefclient: CEF 不存在: $CEF" >&2; exit 127; }
XVFB_PID=
if [ -z "${DISPLAY:-}" ]; then
    XVFB=${AGENTOS_XVFB:-/opt/agentos/bin/Xvfb}
    [ -x "$XVFB" ] || XVFB=$(command -v Xvfb 2>/dev/null || true)
    [ -x "$XVFB" ] || { echo "agent-cefclient: 缺少 Xvfb" >&2; exit 127; }
    "$XVFB" :99 -screen 0 1280x800x24 -nolisten tcp >/var/agent/xvfb.log 2>&1 &
    XVFB_PID=$!
    export DISPLAY=:99
    sleep 2
fi
"$CEF" --headless=new --ozone-platform=headless "$@" &
CEF_PID=$!
trap 'kill "$XVFB_PID" 2>/dev/null' EXIT INT TERM
wait "$CEF_PID"
CEFWRAP
chmod 755 "$OUT/bin/agent-cefclient"

echo "11-browser-deps: 已收 $(find "$LIBDIR" -maxdepth 1 -type f | wc -l) 个库，$(du -sh "$LIBDIR" | cut -f1)；Xvfb/xauth/xvfb-run/xkbcomp + xkb $(du -sh "$OUT/browser/xkb" 2>/dev/null | cut -f1 || echo 0)"
