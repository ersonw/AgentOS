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
# 用真实 mkdir 探针判断 HOME，失败就落到数据盘上的固定 HOME。
if [ -z "${HOME:-}" ] || ! mkdir -p "$HOME/.agentos-cb-probe" 2>/dev/null; then
  if [ -d /var/agent ]; then HOME=/var/agent/cbhome; export HOME; fi
else
  rmdir "$HOME/.agentos-cb-probe" 2>/dev/null || true
fi
if [ -d /var/agent ] && [ -z "${CUSTOMBROWSER_DATA_DIR:-}" ]; then
  CUSTOMBROWSER_DATA_DIR=/var/agent/cbhome/.local/share/CustomBrowser
fi
DATA_DIR="${CUSTOMBROWSER_DATA_DIR:-${XDG_DATA_HOME:-${HOME}/.local/share}/CustomBrowser}"
SOCK="${CUSTOMBROWSER_SOCKET:-$DATA_DIR/custombrowser.sock}"
CFG="$DATA_DIR/config.dat"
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

cmd_serve() {
  if [ -S "$SOCK" ] && wait_health; then
    printf 'backend already running: %s\n' "$SOCK"
    return 0
  fi
  [ -f "$CFG" ] || "$PREFIX/bin/custombrowser" -init -config "$CFG" >/dev/null 2>&1 || true
  have xvfb-run || die "xvfb-run is required for headless CEF"
  rm -f "$WEB_READY" 2>/dev/null || true
  log="$DATA_DIR/backend.log"
  # BusyBox 有 setsid 没有 nohup；setsid 让后端脱离当前 SSH/TUI 会话。
  CUSTOMBROWSER_CEFCLIENT="${CUSTOMBROWSER_CEFCLIENT:-$PREFIX/cef/cefclient}" \
  CUSTOMBROWSER_WEB_LISTEN="${CUSTOMBROWSER_WEB_LISTEN:-127.0.0.1:0}" \
  CUSTOMBROWSER_WEB_READY_FILE="$WEB_READY" \
    setsid "$PREFIX/bin/custombrowser-headless" -config "$CFG" -socket "$SOCK" \
    >"$log" 2>&1 &
  i=0
  while [ $i -lt 40 ]; do
    if [ -S "$SOCK" ]; then
      printf 'backend started: %s\n' "$SOCK"
      cmd_health
      return 0
    fi
    sleep 0.5
    i=$((i + 1))
  done
  [ -f "$log" ] && tail -20 "$log" >&2
  die "backend did not create $SOCK"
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

cmd_web() {
  ensure_backend
  i=0
  while [ $i -lt 40 ]; do [ -s "$WEB_READY" ] && break; sleep 0.25; i=$((i + 1)); done
  [ -s "$WEB_READY" ] || die "web console is not ready: $WEB_READY"
  "$JQ" -r '.url' "$WEB_READY"
}

cmd_view() {
  name=${1:-}
  [ -n "$name" ] || die "usage: cb view NAME|ID"
  ensure_backend
  [ -s "$WEB_READY" ] || cmd_web >/dev/null || die "web console is not available"
  token=$("$JQ" -r '.token' "$WEB_READY")
  listen=$("$JQ" -r '.listen' "$WEB_READY")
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
