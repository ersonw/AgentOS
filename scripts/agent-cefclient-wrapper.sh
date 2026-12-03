#!/bin/sh
# AgentOS 的 CEF 启动包装：给 GTK 一个私有 Xvfb，同时强制 headless 渲染。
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
# /opt/agentos/custombrowser/lib。直接 SSH 调用时没有 tool.c 注入的
# LD_LIBRARY_PATH，实测 `libX11.so.6: cannot open shared object file`。
LD_LIBRARY_PATH=/opt/agentos/lib/custombrowser:/opt/agentos/custombrowser/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
export LD_LIBRARY_PATH
# CEF 默认把缓存/配置写 $HOME/.config；squashfs 的 /root 只读，root 登录下
# 会直接 `Failed to get the path for 1001` 或 cache 写失败。统一落到数据盘。
if [ -z "${HOME:-}" ] || [ "$HOME" = "/root" ]; then
    HOME=${AGENTOS_CB_HOME:-/var/agent/cbhome}
    export HOME
fi
mkdir -p "$HOME/.config" "$HOME/.cache" 2>/dev/null || true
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
