#!/bin/sh
# AgentOS 的 CEF 启动包装：给 GTK 一个私有 Xvfb，并强制走 X11 窗口 +
# Mesa/GLX 软件渲染。E320 实测：headless/OSR 在 guest 里要么 SIGTRAP，
# 要么 Page.captureScreenshot 挂住；窗口模式 + Xvfb + swrast 才能稳定返回
# 可见 PNG。CustomBrowser 后端会给 cefclient 追加 --disable-gpu，这里必须
# 把它过滤掉，否则软件合成路径又回到白屏。
# 真实 CEF 路径优先取环境变量；E300 起浏览器本体在只读根
# /opt/agentos/custombrowser，旧数据盘路径作为兼容兜底。
if [ -n "${AGENTOS_CEFCLIENT:-}" ]; then
    CEF=$AGENTOS_CEFCLIENT
elif [ -x /opt/agentos/custombrowser/cef/cefclient ]; then
    CEF=/opt/agentos/custombrowser/cef/cefclient
else
    CEF=/var/agent/cb/cef/cefclient
fi
[ -x "$CEF" ] || { echo "agent-cefclient: CEF 不存在: $CEF" >&2; exit 127; }
# CEF 的 helper 子进程会用 execlp 找同名 cefclient；只传绝对路径不够，
# 实测 `cefclient --help` 在 guest 里报 FATAL: execlp failed。
PATH=$(dirname "$CEF"):/opt/agentos/custombrowser/bin:/opt/agentos/bin:/bin:/usr/bin${PATH:+:$PATH}
export PATH
# CEF 的系统库在 /opt/agentos/lib/custombrowser；浏览器自带 Qt/ICU 在
# /opt/agentos/custombrowser/lib；CEF 自带 ANGLE 在 cef 目录。直接 SSH 调用时
# 没有 tool.c 注入的 LD_LIBRARY_PATH，实测 `libX11.so.6` 找不到。
CEF_LIBDIR=${AGENTOS_CEF_LIBDIR:-/opt/agentos/lib/custombrowser}
CEF_PREFIX=$(dirname "$(dirname "$CEF")")
CEF_DRI=${AGENTOS_CEF_DRI:-$CEF_LIBDIR/dri}
LD_LIBRARY_PATH=$CEF_LIBDIR:$CEF_PREFIX/lib:$CEF_PREFIX/cef${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
export LD_LIBRARY_PATH
# E320 根因：guest 没有 Mesa 的 GLX vendor 库和 swrast DRI 驱动时，CEF
# 的 GPU 进程初始化失败后退回 X11SoftwareBitmapPresenter；该路径在 guest
# 里 XGetWindowAttributes 失败，截图纯白或挂住。LIBGL_DRIVERS_PATH 指向
# 随镜像发布的 dri/swrast_dri.so；不设 LIBGL_ALWAYS_SOFTWARE（实测它会
# 让 CEF 的 ANGLE GLX 初始化卡住，导致 CDP 截图超时）。
LIBGL_DRIVERS_PATH=$CEF_DRI
export LIBGL_DRIVERS_PATH
# CEF 的字体枚举依赖 fontconfig；guest 原先没有 fonts.conf，CEF 日志
# `Could not find any font: Sans, sans`，页面文字不绘制。字体和最小配置
# 随 payload 发到 /opt/agentos/share。文件不存在时不强设，保留可诊断日志。
CEF_FONTCONFIG=${AGENTOS_CEF_FONTCONFIG:-/opt/agentos/share/fontconfig/fonts.conf}
if [ -f "$CEF_FONTCONFIG" ]; then
    FONTCONFIG_FILE=$CEF_FONTCONFIG
    export FONTCONFIG_FILE
fi
mkdir -p /var/agent/fc-cache 2>/dev/null || true
# CEF 默认把缓存/配置写 $HOME/.config；squashfs 的 /root 只读，root 登录下
# 会直接 `Failed to get the path for 1001` 或 cache 写失败。统一落到数据盘。
if [ -z "${HOME:-}" ] || [ "$HOME" = "/root" ]; then
    HOME=${AGENTOS_CB_HOME:-/var/agent/cbhome}
    export HOME
fi
mkdir -p "$HOME/.config" "$HOME/.cache" 2>/dev/null || true
# Chromium 的 shader cache / GPU cache 不只看 HOME，还会读 XDG_CACHE_HOME。
# guest 里该变量继承成 /root/.cache（squashfs 只读），CEF 日志
# `Failed to create /root/.cache for shader cache (Read-only file system)---disabling.`
# 之后 GPU 合成被关掉，截图就会纯白或挂住。显式钉到数据盘。
XDG_CACHE_HOME=$HOME/.cache
XDG_CONFIG_HOME=$HOME/.config
XDG_DATA_HOME=$HOME/.local/share
export XDG_CACHE_HOME XDG_CONFIG_HOME XDG_DATA_HOME
XVFB_PID=
if [ -z "${DISPLAY:-}" ]; then
    XVFB=${AGENTOS_XVFB:-/opt/agentos/bin/Xvfb}
    [ -x "$XVFB" ] || XVFB=$(command -v Xvfb 2>/dev/null || true)
    [ -x "$XVFB" ] || { echo "agent-cefclient: 缺少 Xvfb" >&2; exit 127; }
    "$XVFB" :99 -screen 0 1280x800x24 -nolisten tcp >/var/agent/xvfb.log 2>&1 &
    XVFB_PID=$!
    export DISPLAY=:99
    i=0
    while [ $i -lt 40 ]; do
        [ -S /tmp/.X11-unix/X99 ] && break
        kill -0 "$XVFB_PID" 2>/dev/null || break
        sleep 0.25
        i=$((i + 1))
    done
fi
# 后端 BuildArgs 会传 --disable-gpu / --disable-gpu-compositing，
# 这两个开关在 guest 里正是白屏路径。这里逐行过滤，保留 URL 等带空格参数。
ARG_FILE=$(mktemp /tmp/agent-cef-args.XXXXXX) || exit 1
FILTERED=$(mktemp /tmp/agent-cef-args.XXXXXX) || exit 1
printf '%s\n' "$@" > "$ARG_FILE"
grep -v -E '^--(disable-gpu|disable-gpu-compositing|headless|ozone-platform=headless)(=.*)?$' \
    "$ARG_FILE" > "$FILTERED" || true
set --
while IFS= read -r arg; do
    [ -n "$arg" ] && set -- "$@" "$arg"
done < "$FILTERED"
rm -f "$ARG_FILE" "$FILTERED"
# --use-gl=angle --use-angle=gl 走 ANGLE 的 GLX 后端；Xvfb 的 GLX 由
# libGLX_mesa.so.0 + dri/swrast_dri.so 提供。实测该组合下 CDP
# Page.captureScreenshot 返回含文字的 800x522 PNG。
"$CEF" --no-sandbox --ozone-platform=x11 --use-gl=angle --use-angle=gl \
    --disable-gpu-process-crash-limit "$@" &
CEF_PID=$!
trap 'kill "$XVFB_PID" 2>/dev/null' EXIT INT TERM
wait "$CEF_PID"
