#!/bin/sh
# cb-agentos.sh — AgentOS 的 CustomBrowser 控制台客户端。
# 原厂 cb 依赖 python3；AgentOS 的只读 BusyBox 根没有 python3，因此这里用
# 自带静态 jq + curl 实现同样的控制台 API。保留 create/start/stop/status/cdp/
# list/web/view/serve/stop-server 核心命令，启动时自动落到可写数据盘。
set -eu

SELF=$(readlink -f "$0" 2>/dev/null || printf '%s' "$0")
BIN_DIR=$(CDPATH= cd -- "$(dirname -- "$SELF")" && pwd)
PREFIX=$(dirname "$BIN_DIR")
PATH="$BIN_DIR:/opt/agentos/bin:/bin:/sbin:/usr/bin:/usr/sbin${PATH:+:$PATH}"
export PATH
LD_LIBRARY_PATH="/opt/agentos/lib/custombrowser:/opt/agentos/custombrowser/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LD_LIBRARY_PATH

# root 的 /root 在只读 squashfs 上：test -w 只看 mode，会误判可写。
# AgentOS 的数据盘固定挂在 /var/agent；只要它在，就统一使用数据盘上的
# HOME，避免 /root 只读时 custombrowser 把 profile/key 落到错误位置。
if [ -d /var/agent ]; then
  HOME=${AGENTOS_CB_HOME:-/var/agent/cbhome}
  export HOME
fi
if [ -d /var/agent ] && [ -z "${CUSTOMBROWSER_DATA_DIR:-}" ]; then
  CUSTOMBROWSER_DATA_DIR=/var/agent/cbhome/.local/share/CustomBrowser
  export CUSTOMBROWSER_DATA_DIR
fi
DATA_DIR="${CUSTOMBROWSER_DATA_DIR:-${XDG_DATA_HOME:-${HOME}/.local/share}/CustomBrowser}"
SOCK="${CUSTOMBROWSER_SOCKET:-$DATA_DIR/custombrowser.sock}"
CFG="$DATA_DIR/config.dat"
KEY="$DATA_DIR/custombrowser.db.key"
WEB_READY="${CUSTOMBROWSER_WEB_READY_FILE:-$DATA_DIR/web-console.json}"
mkdir -p "$DATA_DIR" 2>/dev/null || true
[ -d "$DATA_DIR" ] || { printf 'error: 数据目录不可写: %s\n' "$DATA_DIR" >&2; exit 1; }

JQ=${JQ:-/opt/agentos/bin/jq}
if [ ! -x "$JQ" ]; then JQ=$(command -v jq 2>/dev/null || true); fi
[ -n "$JQ" ] || { printf 'error: jq is required (expected /opt/agentos/bin/jq)\n' >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }
die() { printf 'error: %s\n' "$1" >&2; exit 1; }
warn() { printf 'warning: %s\n' "$1" >&2; }
[ -x "$PREFIX/bin/custombrowser" ] || die "backend not found under $PREFIX"
have curl || die "curl is required"

[ -z "${CUSTOMBROWSER_CEFCLIENT:-}" ] && [ -x /opt/agentos/bin/agent-cefclient ] && \
  CUSTOMBROWSER_CEFCLIENT=/opt/agentos/bin/agent-cefclient
export CUSTOMBROWSER_CEFCLIENT 2>/dev/null || true

api() {
  method=$1
  path=$2
  body=${3:-}
  if [ -n "$body" ]; then
    curl -sS --max-time "${CUSTOMBROWSER_API_TIMEOUT:-30}" --unix-socket "$SOCK" \
      -X "$method" -H 'Content-Type: application/json' --data-binary "$body" \
      "http://unix$path"
  else
    curl -sS --max-time "${CUSTOMBROWSER_API_TIMEOUT:-10}" --unix-socket "$SOCK" \
      -X "$method" "http://unix$path"
  fi
}

health() { api GET /api/health >/dev/null 2>&1; }

wait_health() {
  i=0
  while [ $i -lt 40 ]; do
    if health; then return 0; fi
    sleep 0.25
    i=$((i + 1))
  done
  return 1
}

profile_key_ok() {
  # custombrowser 的 profile key 必须是 base64 的 32 字节（正常 43 B）。
  # 旧路径留下的 0 B key 会让后端报 database key must decode to 32 bytes。
  [ -f "$KEY" ] || return 1
  size=$(wc -c < "$KEY" 2>/dev/null || echo 0)
  [ "$size" -ge 43 ] 2>/dev/null
}

reinit_profile() {
  size=$(wc -c < "$KEY" 2>/dev/null || echo 0)
  stamp=$(date +%s 2>/dev/null || echo 0)
  backup="$DATA_DIR.broken-$stamp"
  warn "browser profile key invalid (${size}B); 备份 $DATA_DIR -> $backup 并重新初始化"
  mv "$DATA_DIR" "$backup" || die "无法备份损坏的 browser profile: $DATA_DIR"
  mkdir -p "$DATA_DIR" || die "无法重建 browser profile: $DATA_DIR"
  CFG="$DATA_DIR/config.dat"
  KEY="$DATA_DIR/custombrowser.db.key"
  SOCK="${CUSTOMBROWSER_SOCKET:-$DATA_DIR/custombrowser.sock}"
  WEB_READY="${CUSTOMBROWSER_WEB_READY_FILE:-$DATA_DIR/web-console.json}"
}

start_headless_display() {
  # AgentOS 的只读 squashfs 没有 xvfb-run；上一版 cb serve 强制依赖它，
  # 在 guest 里直接 rc=127。CEF 只需要一个私有 X display，这里直接拉
  # /opt/agentos/bin/Xvfb，并显式检查 socket 真的起来，不再假设 xvfb-run 存在。
  # E320：必须同时导出 Mesa swrast 与 fontconfig；否则 CEF 的 GPU 进程
  # 初始化失败后退回软件位图，Page.captureScreenshot 在 guest 里纯白/挂住。
  export LIBGL_DRIVERS_PATH="${CUSTOMBROWSER_LIBGL_DRIVERS_PATH:-/opt/agentos/lib/custombrowser/dri}"
  if [ -f /opt/agentos/share/fontconfig/fonts.conf ]; then
    export FONTCONFIG_FILE="${CUSTOMBROWSER_FONTCONFIG:-/opt/agentos/share/fontconfig/fonts.conf}"
  fi
  export XDG_CACHE_HOME="${XDG_CACHE_HOME:-${HOME}/.cache}"
  export XDG_CONFIG_HOME="${XDG_CONFIG_HOME:-${HOME}/.config}"
  mkdir -p "$XDG_CACHE_HOME" /var/agent/fc-cache 2>/dev/null || true
  display=${CUSTOMBROWSER_DISPLAY:-:99}
  num=${display#:}
  if [ -S "/tmp/.X11-unix/X$num" ]; then
    DISPLAY=$display
    export DISPLAY
    return 0
  fi
  xvfb=$(command -v Xvfb 2>/dev/null || true)
  if [ -z "$xvfb" ] && [ -x /opt/agentos/bin/Xvfb ]; then xvfb=/opt/agentos/bin/Xvfb; fi
  [ -n "$xvfb" ] || die "Xvfb is required for windowed CEF"
  mkdir -p /tmp/.X11-unix 2>/dev/null || true
  "$xvfb" "$display" -screen 0 "${CUSTOMBROWSER_SCREEN:-1280x800x24}" -nolisten tcp \
    >"$DATA_DIR/xvfb.log" 2>&1 &
  echo "$!" >"$DATA_DIR/xvfb.pid"
  i=0
  while [ $i -lt 40 ]; do
    [ -S "/tmp/.X11-unix/X$num" ] && break
    sleep 0.25
    i=$((i + 1))
  done
  if [ ! -S "/tmp/.X11-unix/X$num" ]; then
    [ -f "$DATA_DIR/xvfb.log" ] && tail -20 "$DATA_DIR/xvfb.log" >&2
    die "Xvfb did not create $display"
  fi
  DISPLAY=$display
  export DISPLAY
}

cmd_serve() {
  if [ -S "$SOCK" ]; then
    if wait_health; then
      printf 'backend already running: %s\n' "$SOCK"
      return 0
    fi
    warn "removing stale backend socket: $SOCK"
    rm -f "$SOCK" "$SOCK.rpc"
  fi
  if [ -f "$CFG" ] && ! profile_key_ok; then
    reinit_profile
  fi
  [ -f "$CFG" ] || "$PREFIX/bin/custombrowser" -init -config "$CFG" >/dev/null 2>&1 || true
  if [ -f "$CFG" ] && ! profile_key_ok; then
    reinit_profile
    "$PREFIX/bin/custombrowser" -init -config "$CFG" >/dev/null 2>&1 || true
  fi
  # 新建 profile 的 key 只有 43 B；AgentOS 的数据盘可能刚格式化，必须显式
  # sync，否则 QEMU/真机硬断电后 ext4 只留下 0 B key，下次启动要重建 profile。
  sync 2>/dev/null || true
  start_headless_display
  rm -f "$WEB_READY" 2>/dev/null || true
  log="$DATA_DIR/backend.log"
  # BusyBox 有 setsid 没有 nohup；setsid 让后端脱离当前 SSH/TUI 会话。
  # 不再经过包自带的 custombrowser-headless：那个脚本内部写死 xvfb-run，
  # 而 AgentOS 的镜像里没有它；直接 exec custombrowser，由本脚本提供 DISPLAY。
  # Web 控制台默认监听所有网卡，远程浏览器才能打开；端口固定 6081 便于放行/映射。
  # 只要本机访问时可设 CUSTOMBROWSER_WEB_LISTEN=127.0.0.1:0 回到回环临时端口。
  # 注意：前置赋值里的变量不会参与同一命令后续参数的展开（Bash/ash 都如此），
  # 所以监听地址必须先在本 shell 里定好，再传给 custombrowser。
  CUSTOMBROWSER_WEB_LISTEN="${CUSTOMBROWSER_WEB_LISTEN:-0.0.0.0:${CUSTOMBROWSER_WEB_PORT:-6081}}"
  CUSTOMBROWSER_CEFCLIENT="${CUSTOMBROWSER_CEFCLIENT:-$PREFIX/cef/cefclient}" \
  CUSTOMBROWSER_PREFIX="$PREFIX" \
  CUSTOMBROWSER_LAUNCH_MODE=windowed \
  CUSTOMBROWSER_WEB_LISTEN="$CUSTOMBROWSER_WEB_LISTEN" \
  CUSTOMBROWSER_WEB_READY_FILE="$WEB_READY" \
    setsid "$PREFIX/bin/custombrowser" -config "$CFG" -socket "$SOCK" \
    -web-listen "$CUSTOMBROWSER_WEB_LISTEN" -web-ready-file "$WEB_READY" \
    >"$log" 2>&1 &
  i=0
  while [ $i -lt 40 ]; do
    if [ -S "$SOCK" ] && health; then
      printf 'backend started: %s\n' "$SOCK"
      cmd_health
      sync 2>/dev/null || true
      profile_key_ok || warn "profile key invalid after backend start; 下次启动会重建 profile"
      return 0
    fi
    sleep 0.5
    i=$((i + 1))
  done
  rm -f "$SOCK" "$SOCK.rpc" 2>/dev/null || true
  [ -f "$log" ] && tail -20 "$log" >&2
  die "backend did not become healthy on $SOCK"
}

cmd_health() { api GET /api/health; printf '\n'; }

ensure_backend() {
  if [ -S "$SOCK" ] && wait_health; then return 0; fi
  if [ -S "$SOCK" ]; then
    warn "removing stale backend socket: $SOCK"
    rm -f "$SOCK" "$SOCK.rpc"
  fi
  cmd_serve >/dev/null
}

cmd_list() {
  ensure_backend
  api GET /api/workspaces | "$JQ" -r '.[] | [.id,.state,.name,.cdp_port] | @tsv' | \
    awk 'BEGIN {print "ID\tSTATE\tNAME\tCDP"} {print}'
}

find_id() {
  name=$1
  [ -n "$name" ] || die "workspace name or id is required"
  ensure_backend
  api GET /api/workspaces | "$JQ" -r --arg want "$name" \
    '.[] | select(.id==$want or .name==$want) | .id' 2>/dev/null | head -n 1
}

cmd_create() {
  name=${1:-}
  [ -n "$name" ] || die "usage: cb create NAME"
  ensure_backend
  existing=$(find_id "$name" 2>/dev/null || true)
  if [ -n "$existing" ]; then printf 'workspace already exists: %s\n' "$existing"; return 0; fi
  body=$("$JQ" -nc --arg name "$name" '{name:$name,network_mode:"off",browser_mode:"external"}')
  api POST /api/workspaces "$body"; printf '\n'
}

cmd_start() {
  name=${1:-}
  [ -n "$name" ] || die "usage: cb start NAME|ID [URL]"
  url=${2:-https://example.com}
  id=$(find_id "$name")
  [ -n "$id" ] || die "workspace not found: $name"
  ensure_backend
  cdp=${CUSTOMBROWSER_CDP_PORT:-0}
  body=$("$JQ" -nc --arg url "$url" --arg cdp "$cdp" \
    '{browser_mode:"external",initial_url:$url,cdp_port:($cdp|tonumber? // 0)}')
  api POST "/api/workspaces/$id/start" "$body"; printf '\n'
  cmd_cdp "$id" 2>/dev/null || true
}

cmd_stop() { name=${1:-}; [ -n "$name" ] || die "usage: cb stop NAME|ID"; id=$(find_id "$name"); [ -n "$id" ] || die "workspace not found: $name"; ensure_backend; api POST "/api/workspaces/$id/stop"; printf '\n'; }
cmd_status() { name=${1:-}; [ -n "$name" ] || die "usage: cb status NAME|ID"; id=$(find_id "$name"); [ -n "$id" ] || die "workspace not found: $name"; ensure_backend; api GET "/api/workspaces/$id"; printf '\n'; }

cmd_cdp() {
  name=${1:-}
  [ -n "$name" ] || die "usage: cb cdp NAME|ID"
  id=$(find_id "$name")
  [ -n "$id" ] || die "workspace not found: $name"
  status=$(api GET "/api/workspaces/$id")
  port=$(printf '%s' "$status" | "$JQ" -r '.cdp_port // empty')
  [ -n "$port" ] || die "workspace has no CDP port: $id"
  printf 'http://127.0.0.1:%s\n' "$port"
  curl -sS --max-time 4 "http://127.0.0.1:$port/json/version" 2>/dev/null || true
  printf '\n'
}

# 0.0.0.0 的 ready-file URL 不能直接给远端用；换成这块机器对外的主 IPv4。
cb_local_ip() {
  for cmd in "ip -4 route get 1.1.1.1" "busybox ip -4 route get 1.1.1.1"; do
    ip=$($cmd 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p' | head -n 1)
    [ -n "$ip" ] && { printf '%s\n' "$ip"; return 0; }
  done
  ip=$(hostname -i 2>/dev/null | awk '{print $1}')
  [ -n "$ip" ] && { printf '%s\n' "$ip"; return 0; }
  return 1
}

cmd_web() {
  ensure_backend
  i=0
  while [ $i -lt 40 ]; do [ -s "$WEB_READY" ] && break; sleep 0.25; i=$((i + 1)); done
  [ -s "$WEB_READY" ] || die "web console is not ready: $WEB_READY"
  url=$("$JQ" -r '.url' "$WEB_READY")
  listen=$("$JQ" -r '.listen' "$WEB_READY")
  case "$listen" in
    0.0.0.0:*)
      ip=$(cb_local_ip 2>/dev/null || true)
      if [ -n "$ip" ]; then
        printf '%s\n' "$url" | sed "s|//0\.0\.0\.0:|//$ip:|"
        return 0
      fi
      ;;
  esac
  printf '%s\n' "$url"
}

cmd_view() {
  name=${1:-}
  [ -n "$name" ] || die "usage: cb view NAME|ID"
  ensure_backend
  [ -s "$WEB_READY" ] || cmd_web >/dev/null || die "web console is not available"
  token=$("$JQ" -r '.token' "$WEB_READY")
  listen=$("$JQ" -r '.listen' "$WEB_READY")
  case "$listen" in 0.0.0.0:*) listen="127.0.0.1:${listen#*:}";; esac
  [ -n "$token" ] && [ -n "$listen" ] || die "web console ready file incomplete"
  id=$(find_id "$name")
  [ -n "$id" ] || die "workspace not found: $name"
  response=$(curl -sS --max-time 10 -X POST -H "X-CustomBrowser-Web-Token: $token" \
    "http://$listen/api/workspaces/$id/remote") || die "web console API request failed"
  remote_url=$(printf '%s' "$response" | "$JQ" -r '.url // empty' 2>/dev/null)
  [ -n "$remote_url" ] || die "could not open remote viewer: $response"
  case "$remote_url" in http://*|https://*) full=$remote_url;; /*) full="http://$listen$remote_url";; *) full="http://$listen/$remote_url";; esac
  case "$full" in *\?*) sep='&';; *) sep='?';; esac
  printf '%s%sconsole_token=%s\n' "$full" "$sep" "$token"
}

cmd_stop_server() {
  if [ -f "$DATA_DIR/backend.pid" ]; then
    pid=$(cat "$DATA_DIR/backend.pid" 2>/dev/null || true)
    [ -n "$pid" ] && kill "$pid" 2>/dev/null || true
    rm -f "$DATA_DIR/backend.pid"
  fi
  ps -eo pid=,args= 2>/dev/null | while read -r pid args; do
    case "$args" in *"$PREFIX/bin/custombrowser"*|*"cefclient --user-data-dir=$DATA_DIR/workspaces/"*) kill "$pid" 2>/dev/null || true;; esac
  done
  rm -f "$SOCK" "$SOCK.rpc" "$WEB_READY" 2>/dev/null || true
  printf 'backend stopped\n'
}

usage() {
  cat <<EOF
Usage: cb COMMAND [ARGS]

Commands:
  health                  Print backend health JSON
  list                    List workspaces (ID, state, name, CDP port)
  create NAME             Create a workspace (uses the AgentOS CEF wrapper)
  start NAME|ID [URL]    Start a workspace and print its CDP endpoint
  stop NAME|ID           Stop a workspace
  status NAME|ID         Print workspace status JSON
  cdp NAME|ID            Print CDP HTTP endpoint and /json/version
  web                     Print the browser web console URL (starts backend)
  view NAME|ID            Print the web console remote page URL
  serve                   Start the backend under Xvfb
  stop-server             Stop the backend and workspace browsers
  help                    Show this help

Environment:
  CUSTOMBROWSER_DATA_DIR  Data directory (default /var/agent/cbhome/.local/share/CustomBrowser)
  CUSTOMBROWSER_CEFCLIENT AgentOS CEF wrapper (default /opt/agentos/bin/agent-cefclient)
EOF
}

case "${1:-}" in
  health) cmd_health ;;
  list|workspaces) cmd_list ;;
  create) shift; cmd_create "$@" ;;
  start) shift; cmd_start "$@" ;;
  stop) shift; cmd_stop "$@" ;;
  status) shift; cmd_status "$@" ;;
  cdp) shift; cmd_cdp "$@" ;;
  web|console) cmd_web ;;
  view|open) shift; cmd_view "$@" ;;
  serve) cmd_serve ;;
  stop-server) cmd_stop_server ;;
  help|-h|--help|"") usage ;;
  *) die "unknown command: $1 (try cb help)" ;;
esac
