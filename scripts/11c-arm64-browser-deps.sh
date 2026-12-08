#!/usr/bin/env bash
# 11c-arm64-browser-deps.sh — arm64 CustomBrowser/CEF 的系统运行时
#
# 11-browser-deps.sh 只能用宿主 ldd 收 x86_64；arm64 包在 amd64 宿主上不能 ldd。
# 本脚本从真实 arm64 Ubuntu rootfs（debootstrap/ubuntu-base）按 ELF NEEDED 闭包
# 收 GTK/X11/NSS 库，并带 Xvfb/xauth/xkbcomp/xkb。缺 rootfs 时硬失败，不产出
# “浏览器装了但起不来”的镜像。
#
# E322：payload 没有 CB 本体时（用户卸载 CustomBrowser、等新 .run），本来就没有
# cefclient 需要这套依赖，直接跳过；有包时仍按原路径硬校验，缺库缺 rootfs 都失败。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
OUT=${OUT:-$SRC/build/payload}
ROOT=${ARM64_SYSROOT:-$AGO_ROOT/arm64-base}
CEF=${CEF_BIN:-$OUT/custombrowser/cef/cefclient}
LIBDIR="$OUT/lib/custombrowser"

if [ ! -d "$OUT/custombrowser" ]; then
    echo "11c-arm64-browser-deps: payload 无 custombrowser（本次不含 CB 本体），跳过"
    exit 0
fi
[ -x "$CEF" ] || { echo "11c-arm64-browser-deps: 缺 $CEF" >&2; exit 1; }
[ -d "$ROOT/usr/lib/aarch64-linux-gnu" ] || { echo "11c-arm64-browser-deps: 缺 arm64 rootfs $ROOT" >&2; exit 1; }
for b in Xvfb xauth xkbcomp; do
  [ -x "$ROOT/usr/bin/$b" ] || { echo "11c-arm64-browser-deps: arm64 rootfs 缺 /usr/bin/$b" >&2; exit 1; }
done

rm -rf "$LIBDIR"; mkdir -p "$LIBDIR" "$OUT/bin" "$OUT/browser"
# E320：窗口化 CEF 的 ANGLE GLX 需要 Mesa 的 swrast DRI；11c 的 .so 兜底
# 只扫目录，不会进 dri 子目录，必须显式复制，否则 guest 截图白屏/挂住。
SWRAST="$ROOT/usr/lib/aarch64-linux-gnu/dri/swrast_dri.so"
[ -f "$SWRAST" ] || { echo "11c-arm64-browser-deps: 缺 $SWRAST" >&2; exit 1; }
mkdir -p "$LIBDIR/dri"
cp -Lf "$SWRAST" "$LIBDIR/dri/swrast_dri.so"
chmod 755 "$LIBDIR/dri/swrast_dri.so"
echo "11c-arm64-browser-deps: 收 swrast ($(stat -c%s "$SWRAST") B)"
# CEF 字体枚举依赖 fontconfig；只读根没有 /etc/fonts，也没有 TTF。
FONT_SRC="$ROOT/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
[ -f "$FONT_SRC" ] || { echo "11c-arm64-browser-deps: 缺 $FONT_SRC" >&2; exit 1; }
mkdir -p "$OUT/share/fonts" "$OUT/share/fontconfig"
cp -Lf "$FONT_SRC" "$OUT/share/fonts/DejaVuSans.ttf"
# E329：DejaVu 没有汉字，CEF 页面中文会整段方框；补一份 CJK 回落字体。
# 字体文件跨架构通用，直接取 amd64 构建机上的系统字体，不要求 arm64 rootfs 自带。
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
    echo "11c-arm64-browser-deps: !! 宿主缺 CJK 字体（apt install fonts-droid-fallback），中文会显示方框" >&2
    exit 1
}
cp -Lf "$CJK_SRC" "$OUT/share/fonts/$(basename "$CJK_SRC")"
install -m 644 "$SRC/scripts/agent-cef-fonts.conf" "$OUT/share/fontconfig/fonts.conf"
echo "11c-arm64-browser-deps: 字体 DejaVuSans + $(basename "$CJK_SRC") ($(stat -c%s "$CJK_SRC") B) + fontconfig 最小配置"
copied=0
resolve() {
  local n=$1 d
  for d in "$ROOT/usr/lib/aarch64-linux-gnu" "$ROOT/lib/aarch64-linux-gnu"; do
    [ -e "$d/$n" ] && { echo "$d/$n"; return 0; }
  done
  find "$ROOT/usr/lib/aarch64-linux-gnu" "$ROOT/lib/aarch64-linux-gnu" -maxdepth 1 -name "$n*" -type f -print -quit 2>/dev/null
}
collect() {
  local elf=$1 n p
  readelf -d "$elf" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | while read -r n; do
    case "$n" in
      libc.so.6|libm.so.6|libgcc_s.so.1|libstdc++.so.6|ld-linux-aarch64.so.1) continue;;
      # CEF 自带、已在 custombrowser/cef 树里的库，不重复收进 lib/custombrowser。
      libcef.so|libEGL.so|libGLESv2.so|libvk_swiftshader.so) continue;;
    esac
    p=$(resolve "$n")
    [ -n "$p" ] || { echo "11c-arm64-browser-deps: 解析不到 $n（$elf）" >&2; return 1; }
    if [ ! -e "$LIBDIR/$n" ]; then
      cp -Lf "$p" "$LIBDIR/$n"
      chmod 755 "$LIBDIR/$n"
      copied=$((copied+1))
      collect "$LIBDIR/$n"
    fi
  done
}
collect "$CEF"
# libcef.so 自身不在系统 lib 目录；单独遍历它的 NEEDED，才能把 GTK/X11 收全。
collect "$(dirname "$CEF")/libcef.so"
collect "$ROOT/usr/bin/Xvfb"
collect "$ROOT/usr/bin/xauth"
collect "$ROOT/usr/bin/xkbcomp"

# NSS 运行时 dlopen 的模块不在 NEEDED 闭包里；GTK 的 pixbuf/输入法模块同理。
for d in "$ROOT"/usr/lib/aarch64-linux-gnu/nss "$ROOT"/usr/lib/aarch64-linux-gnu/gdk-pixbuf-2.0; do
  [ -d "$d" ] || continue
  find "$d" -maxdepth 1 -type f \( -name '*.so*' -o -name 'loaders.cache' \) | while read -r f; do
    cp -Lf "$f" "$LIBDIR/$(basename "$f")"
    chmod 755 "$LIBDIR/$(basename "$f")" 2>/dev/null || true
  done
done
# CEF NSS 显式 dlopen libsqlite3.so.0
SQLITE=$(resolve libsqlite3.so.0)
[ -n "$SQLITE" ] || { echo "11c-arm64-browser-deps: 缺 libsqlite3.so.0" >&2; exit 1; }
cp -Lf "$SQLITE" "$LIBDIR/libsqlite3.so.0"
chmod 755 "$LIBDIR/libsqlite3.so.0"
# CEF 的依赖闭包里有不少运行时 dlopen/Qt 插件边界；11c 先按 NEEDED 收，
# 再用 arm64 rootfs 的 .so 目录兜底（排除会破坏 loader 的 glibc 核心库）。
# 这不是把整机 249MB 全搬：只复制 .so*，不复制静态 .a 和调试文件。
for f in "$ROOT"/usr/lib/aarch64-linux-gnu/*.so* "$ROOT"/lib/aarch64-linux-gnu/*.so*; do
  [ -e "$f" ] || continue
  n=$(basename "$f")
  case "$n" in
    libc.so.6|libm.so.6|libgcc_s.so.1|libstdc++.so.6|ld-linux-aarch64.so.1) continue;;
  esac
  [ -e "$LIBDIR/$n" ] && continue
  cp -Lf "$f" "$LIBDIR/$n" 2>/dev/null || true
  chmod 755 "$LIBDIR/$n" 2>/dev/null || true
done

install -m 755 "$ROOT/usr/bin/Xvfb" "$OUT/bin/Xvfb"
install -m 755 "$ROOT/usr/bin/xauth" "$OUT/bin/xauth"
install -m 755 "$ROOT/usr/bin/xkbcomp" "$OUT/bin/xkbcomp"
# xvfb-run 是 shell 脚本，x86 宿主版本可跨架构；mcookie 必须用 arm64 的 util-linux。
install -m 755 /usr/bin/xvfb-run "$OUT/bin/xvfb-run" 2>/dev/null || true
if [ -x "$ROOT/usr/bin/mcookie" ]; then install -m 755 "$ROOT/usr/bin/mcookie" "$OUT/bin/mcookie"; fi
if [ -d "$ROOT/usr/share/X11/xkb" ]; then rm -rf "$OUT/browser/xkb"; cp -a "$ROOT/usr/share/X11/xkb" "$OUT/browser/xkb"; fi
# 供 direct SSH 调用；x86/arm64 共用同一包装器脚本。
install -m 755 "$SRC/scripts/agent-cefclient-wrapper.sh" "$OUT/bin/agent-cefclient"
echo "11c-arm64-browser-deps: $(find "$LIBDIR" -maxdepth 1 -type f | wc -l) 个库，$(du -sh "$LIBDIR" | cut -f1)；Xvfb/xauth/xkbcomp + xkb $(du -sh "$OUT/browser/xkb" | cut -f1)"
