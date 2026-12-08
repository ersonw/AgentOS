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
#   payload/lib/custombrowser/dri/       Mesa swrast（CEF 窗口化 + GLX 截图）
#   payload/share/fonts, fontconfig/      CEF 字体枚举的最小运行时
#   payload/bin/{Xvfb,xauth,xvfb-run}    无桌面环境下 CEF 仍需的虚拟显示
#   payload/browser/xkb                   Xvfb 的键位数据
# 09-rootfs-squashfs.sh 会把它们分别装到 /opt/agentos、/usr/share/X11。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
CB=${CB_DIR:-${AGO_ROOT:-/home/user/agentos}/cb}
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

# E320：CEF 窗口化截图不能只靠 Xvfb 的默认 GLX。guest 缺少 glvnd 的
# Mesa vendor（libGLX_mesa.so.0）和 dri/swrast_dri.so 时，ANGLE GLX
# 初始化失败；退回 X11SoftwareBitmapPresenter 后 XGetWindowAttributes
# 在 guest 里失败，Page.captureScreenshot 纯白或挂住。这里按真实 ldconfig
# 路径显式收 Mesa 软件栈，并用 swrast 的 ldd 闭包补齐 libLLVM/libdrm 等。
copy_soname() {
    local name=$1 path
    [ -e "$LIBDIR/$name" ] && return 0
    path=$(find /usr/lib/x86_64-linux-gnu /lib/x86_64-linux-gnu -maxdepth 1 \
        -name "$name" -type f -print -quit 2>/dev/null)
    [ -n "$path" ] || path=$(find /usr/lib/x86_64-linux-gnu /lib/x86_64-linux-gnu \
        -name "$name*" -type f -print -quit 2>/dev/null)
    [ -n "$path" ] || return 1
    cp -Lf "$path" "$LIBDIR/$name"
    chmod 755 "$LIBDIR/$name"
    copied=$((copied + 1))
}
SWRAST=$(find /usr/lib/x86_64-linux-gnu/dri /usr/lib/dri -name swrast_dri.so \
    -type f -print -quit 2>/dev/null || true)
if [ -z "$SWRAST" ]; then
    echo "11-browser-deps: !! 宿主缺 dri/swrast_dri.so（CEF 截图会白屏）" >&2
    exit 1
fi
mkdir -p "$LIBDIR/dri"
cp -Lf "$SWRAST" "$LIBDIR/dri/swrast_dri.so"
chmod 755 "$LIBDIR/dri/swrast_dri.so"
echo "11-browser-deps: 收 swrast -> $(basename "$SWRAST") ($(stat -c%s "$SWRAST") B)"
copy_deps "$SWRAST"
for n in libGLX_mesa.so.0 libEGL_mesa.so.0 libglapi.so.0 libX11-xcb.so.1 \
         libxcb-dri3.so.0 libxcb-present.so.0 libxcb-sync.so.1 \
         libxcb-xfixes.so.0 libxshmfence.so.1; do
    copy_soname "$n" || echo "11-browser-deps: 可选 GL 库缺 $n" >&2
done
# libGLX_mesa 的 ldd 闭包还要 libxcb-glx/dri2/randr 等；逐个再收一遍。
GLX_MESA=$(find /usr/lib/x86_64-linux-gnu /lib/x86_64-linux-gnu -maxdepth 1 \
    -name libGLX_mesa.so.0 -type f -print -quit 2>/dev/null || true)
[ -n "$GLX_MESA" ] && copy_deps "$GLX_MESA"

# CEF 的字体枚举依赖 fontconfig；只读根没有 /etc/fonts，也没有 TTF。
# 不带字体时 CEF 日志 `Could not find any font: Sans, sans`，页面文字不绘制。
FONT_SRC=$(find /usr/share/fonts -name DejaVuSans.ttf -type f -print -quit 2>/dev/null || true)
if [ -n "$FONT_SRC" ]; then
    mkdir -p "$OUT/share/fonts" "$OUT/share/fontconfig"
    cp -Lf "$FONT_SRC" "$OUT/share/fonts/DejaVuSans.ttf"
    install -m 644 "$SRC/scripts/agent-cef-fonts.conf" "$OUT/share/fontconfig/fonts.conf"
    echo "11-browser-deps: 字体 $(basename "$FONT_SRC") + fontconfig 最小配置"
else
    echo "11-browser-deps: !! 宿主缺 DejaVuSans.ttf，CEF 页面将无字" >&2
    exit 1
fi
# E329：DejaVu 没有汉字，CEF 页面中文全是方框（QEMU 实测标题“中文渲染测试”
# 显示成 6 个 □）。必须有第二份 CJK 回落字体；DroidSansFallbackFull 4.0MB、
# 28,601 字形，体积最小且是简体优先，只覆盖 CJK 不覆盖拉丁，所以 DejaVu 仍要留。
CJK_SRC=""
for cand in \
    /usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf \
    /usr/share/fonts/truetype/droid/DroidSansFallback.ttf \
    /usr/share/fonts/truetype/wqy/wqy-microhei.ttc \
    /usr/share/fonts/truetype/wqy/wqy-zenhei.ttc \
    /usr/share/fonts/opentype/noto/NotoSansCJKsc-Regular.otf \
    /usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc; do
    [ -f "$cand" ] && { CJK_SRC=$cand; break; }
done
[ -n "$CJK_SRC" ] || {
    echo "11-browser-deps: !! 宿主缺 CJK 字体（apt install fonts-droid-fallback），中文会显示方框" >&2
    exit 1
}
cp -Lf "$CJK_SRC" "$OUT/share/fonts/$(basename "$CJK_SRC")"
echo "11-browser-deps: CJK 字体 $(basename "$CJK_SRC") ($(stat -c%s "$CJK_SRC") B)"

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

# E320 实测：external 模式不能再用 --headless=new --ozone-platform=headless。
# guest 里该组合要么 OSR/GLX 初始化失败，要么 Page.captureScreenshot 挂住。
# 包装器改为 Xvfb 窗口 + ANGLE GLX + Mesa swrast，并过滤后端追加的
# --disable-gpu；这样 CDP 截图才能返回可见 PNG。包装器随 payload 分发，
# 供 custombrowser 的 CUSTOMBROWSER_CEFCLIENT 使用。
install -m 755 "$SRC/scripts/agent-cefclient-wrapper.sh" "$OUT/bin/agent-cefclient"
chmod 755 "$OUT/bin/agent-cefclient"

echo "11-browser-deps: 已收 $(find "$LIBDIR" -maxdepth 1 -type f | wc -l) 个库，$(du -sh "$LIBDIR" | cut -f1)；Xvfb/xauth/xvfb-run/xkbcomp + xkb $(du -sh "$OUT/browser/xkb" 2>/dev/null | cut -f1 || echo 0)"
