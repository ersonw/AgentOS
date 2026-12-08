#!/usr/bin/env bash
# 11b-custombrowser-full.sh — 把用户上传的 CustomBrowser .run 真正装进 payload
#
# 背景：E298/E299 的 p2 只有 CEF 需要的系统库（/opt/agentos/lib/custombrowser），
# 没有浏览器本体；用户上传的 CustomBrowser-linux-*.run 只有解包记录，镜像里
# `/opt/agentos/custombrowser` 不存在，`custombrowser`/`cefclient` 都跑不了。
#
# 本脚本从 .run 自解压包中取出 payload/bin、payload/cef、payload/lib、payload/share，
# 放到 payload/custombrowser；09-rootfs-squashfs.sh 再复制到 /opt/agentos/custombrowser。
# 不调用安装器的 apt/dnf、getconf、python3 路径：AgentOS 的只读 squashfs 没有这些，
# 直接铺真实 payload 才是可复现的安装。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-$SRC/build/payload}
ARCH=${AGENTOS_ARCH:-$(uname -m)}
case "$ARCH" in
  x86_64|amd64|x64) CB_ARCH=x64 ;;
  aarch64|arm64)    CB_ARCH=arm64 ;;
  *) echo "11b-custombrowser: 不支持的架构 $ARCH"; exit 1 ;;
esac
# cbmcpd：/mcp 的 HTTP -> stdio 网关。它的二进制与浏览器本体分开装，
# 即使本次没有 CustomBrowser .run，也不能把已经放进 payload 的 cbmcpd 弄丢。
CBMCPD_ARCH=$([ "$CB_ARCH" = x64 ] && echo x86_64 || echo aarch64)
CBMCPD_SRC=${CBMCPD_SRC:-$SRC/vendor/cbmcpd/cbmcpd-$CBMCPD_ARCH}
if [ ! -x "$CBMCPD_SRC" ]; then
    echo "11b-custombrowser: 缺 $CBMCPD_SRC（cbmcpd $CBMCPD_ARCH），拒绝出镜像" >&2
    exit 1
fi
file "$CBMCPD_SRC" | grep -q "$([ "$CBMCPD_ARCH" = x86_64 ] && echo x86-64 || echo aarch64)" || {
    echo "11b-custombrowser: $CBMCPD_SRC 不是 $CBMCPD_ARCH ELF" >&2; exit 1; }
if [ -n "${OUT:-}" ]; then
    mkdir -p "$OUT/bin"
    install -m 755 "$CBMCPD_SRC" "$OUT/bin/cbmcpd"
    echo "11b-custombrowser: cbmcpd $(stat -c%s "$OUT/bin/cbmcpd") B（$CBMCPD_ARCH）"
fi
RUN=${CB_RUN:-$SRC/build/custombrowser-in/CustomBrowser-linux-$CB_ARCH.run}
if [ ! -f "$RUN" ]; then
    echo "11b-custombrowser: 没有 $RUN，跳过（本次镜像不含浏览器本体）"
    exit 0
fi
CACHE=${CB_CACHE:-$SRC/build/custombrowser/$CB_ARCH}
if [ ! -x "$CACHE/payload/bin/custombrowser" ] || [ ! -x "$CACHE/payload/cef/cefclient" ]; then
    echo "11b-custombrowser: 解包 $RUN → $CACHE"
    rm -rf "$CACHE"; mkdir -p "$CACHE"
    # .run 是 shell header + tar.gz；偏移 1002 与当前两包实测一致。
    # 用 tail 直接送 tar，避免安装器要求宿主的 getconf/python3/install。
    tail -c +1002 "$RUN" | tar -xzf - -C "$CACHE"
fi
[ -x "$CACHE/payload/bin/custombrowser" ] || { echo "11b-custombrowser: payload 缺 custombrowser"; exit 1; }
[ -x "$CACHE/payload/cef/cefclient" ] || { echo "11b-custombrowser: payload 缺 cefclient"; exit 1; }

rm -rf "$OUT/custombrowser"
mkdir -p "$OUT/custombrowser/bin" "$OUT/custombrowser/cef" "$OUT/custombrowser/share/icons"
# 按原厂 install.sh --disable-gui（= --headless）的清单装：Go 后端、cb、
# headless 启动器、卸载器、remote 与完整 CEF。GUI 包里的 Qt 宿主
# （CustomBrowserQtHost/custombrowser-qt/CustomBrowserDeveloper）和 payload/lib
# 下的 Qt6/ICU 不装——AgentOS 是 Xvfb + 外部 cefclient 路线，Qt 宿主在
# 无 glvnd/xcb-cursor/xkbcommon-x11 的 guest 里起不来，装进去只是白占 ~80M。
for b in custombrowser custombrowser-headless custombrowser-uninstall custombrowser-remote; do
    if [ -f "$CACHE/payload/bin/$b" ]; then
        install -m 755 "$CACHE/payload/bin/$b" "$OUT/custombrowser/bin/$b"
    fi
done
cp -a "$CACHE/payload/cef/." "$OUT/custombrowser/cef/"
# macOS 打包会把 AppleDouble 元数据（._*）塞进 tar；Linux 上没用，别装进镜像。
find "$OUT/custombrowser" -type f -name '._*' -delete 2>/dev/null || true
if [ -f "$CACHE/payload/share/icons/custombrowser.png" ]; then
    install -m 644 "$CACHE/payload/share/icons/custombrowser.png" \
        "$OUT/custombrowser/share/icons/custombrowser.png"
fi
# CEF 仍用 11-browser-deps 收进 /opt/agentos/lib/custombrowser 的 GTK/X11/NSS 闭包。
chmod 755 "$OUT/custombrowser/cef/cefclient" 2>/dev/null || true
# AgentOS 没有 python3；原厂 cb 的 JSON 片段改由静态 jq 承担。
# jq 放在 payload/bin，09 会装到 /opt/agentos/bin/jq。
JQ_ARCH=$([ "$CB_ARCH" = x64 ] && echo amd64 || echo arm64)
JQ_SRC=${JQ_SRC:-$SRC/build/tools/jq-linux-$JQ_ARCH}
if [ ! -x "$JQ_SRC" ]; then
    mkdir -p "$SRC/build/tools"
    curl -fsSL --max-time 60 -o "$JQ_SRC" \
      "https://github.com/jqlang/jq/releases/download/jq-1.7.1/jq-linux-$JQ_ARCH" || {
        echo "11b-custombrowser: 下载 jq 失败（$JQ_SRC）"; exit 1; }
    chmod 755 "$JQ_SRC"
fi
[ -x "$JQ_SRC" ] || { echo "11b-custombrowser: 缺 jq（$JQ_SRC）"; exit 1; }
mkdir -p "$OUT/bin"
cp "$JQ_SRC" "$OUT/bin/jq"
chmod 755 "$OUT/bin/jq"
# cb-agentos.sh 是 AgentOS 的 no-Python 控制台客户端，覆盖原厂 cb。
cp "$SRC/scripts/cb-agentos.sh" "$OUT/custombrowser/bin/cb"
chmod 755 "$OUT/custombrowser/bin/cb"
{
  echo "source=$RUN"
  sha256sum "$RUN" | awk '{print "sha256="$1}'
  date -u +%Y-%m-%dT%H:%M:%SZ | awk '{print "built="$1}'
} > "$OUT/custombrowser/INSTALLED"
echo "11b-custombrowser: $(du -sh "$OUT/custombrowser" | cut -f1)，$(find "$OUT/custombrowser" -type f | wc -l) 个文件；cef=$(stat -c%s "$OUT/custombrowser/cef/libcef.so" 2>/dev/null || echo 0) B"
