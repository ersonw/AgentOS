#!/usr/bin/env bash
# 15-arm64-e2fs.sh — 取 arm64 的 mke2fs/resize2fs（guest 里格式化/扩容数据分区要用）
#
# 为什么不能像 x86 那样直接拷宿主的 /usr/sbin/mke2fs：那是 x86-64 的。
# 这里按 Debian bookworm 的 arm64 索引找真实包名，下载解包，只取二进制与必需的 .so，
# 给二进制设 rpath $ORIGIN/../lib（镜像里 sbin 与 lib 同在 /opt/agentos 下）。
# 解释器保持 /lib/ld-linux-aarch64.so.1 —— p2 里本来就有（llama-server 也要它）。
#
# 产出：/home/user/agentos/arm64/e2fs/{sbin/mke2fs,sbin/resize2fs,lib/*.so*}
set -euo pipefail
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
DEST=${DEST:-$AGO_ROOT/arm64/e2fs}
BASE=${BASE:-https://deb.debian.org/debian/dists/bookworm/main/binary-arm64}
IDX=${IDX:-/tmp/ago-pkgs-arm64.gz}
PKGS=${PKGS:-e2fsprogs libext2fs2 libcom-err2 libblkid1 libuuid1}

mkdir -p "$DEST/sbin" "$DEST/lib" /tmp/ago-deb
[ -s "$IDX" ] || curl -fsSL "$BASE/Packages.gz" -o "$IDX"
echo "  索引 $(stat -c %s "$IDX") B"

echo "[1/3] 解析包路径"
rm -f /tmp/ago-deb/urls.txt
zcat "$IDX" | awk -v want="$PKGS" '
  BEGIN { n = split(want, w, " "); for (i = 1; i <= n; i++) keep[w[i]] = 1 }
  /^Package: / { p = $2 }
  /^Filename: / { if (keep[p]) print $2 }
' > /tmp/ago-deb/urls.txt || true
for p in $PKGS; do
  grep -q "$(echo "$p" | sed 's|^lib|l|')" /tmp/ago-deb/urls.txt 2>/dev/null || true
done
cat /tmp/ago-deb/urls.txt
[ -s /tmp/ago-deb/urls.txt ] || { echo "!! 索引里没找到 $PKGS"; exit 1; }

echo "[2/3] 下载解包"
while read -r fn; do
  f=/tmp/ago-deb/$(basename "$fn")
  [ -s "$f" ] || curl -fsSL "https://deb.debian.org/debian/$fn" -o "$f"
  d=/tmp/ago-deb/x-$(basename "$fn" .deb); rm -rf "$d"; mkdir -p "$d"
  dpkg-deb -x "$f" "$d"
  echo "  $(basename "$fn") → $(du -sh "$d" | cut -f1)"
done < /tmp/ago-deb/urls.txt

echo "[3/3] 取二进制与 .so"
for c in mke2fs resize2fs; do
  src=$(find /tmp/ago-deb/x-* -type f -path "*/sbin/$c" | head -1)
  [ -n "$src" ] || { echo "!! 包里没有 $c"; exit 1; }
  file "$src" | grep -q aarch64 || { echo "!! $c 不是 aarch64"; exit 1; }
  cp -f "$src" "$DEST/sbin/$c"
  patchelf --set-rpath '$ORIGIN/../lib' "$DEST/sbin/$c"
  echo "  sbin/$c $(stat -c %s "$src") B"
done
# 只补这两个二进制真正需要的库（ldd 在 x86 宿主上对 aarch64 无效，直接按 NEEDED 名取）
libs=$(for c in mke2fs resize2fs; do aarch64-linux-gnu-objdump -p "$DEST/sbin/$c" | awk '/NEEDED/{print $2}'; done | sort -u)
echo "  NEEDED: $(echo "$libs" | tr '\n' ' ')"
for l in $libs; do
  case "$l" in
    ld-linux-aarch64.so.1|libc.so.6) continue ;;    # p2 里已有（/lib）
  esac
  src=$(find /tmp/ago-deb/x-* -type f -name "$l*" -o -type l -name "$l" | head -1)
  [ -n "$src" ] || { echo "!! 没找到 $l"; exit 1; }
  cp -a "$src" "$DEST/lib/$(basename "$l")"
  # 带版本号的真身也一起带上（.so.N → .so.N.M 的符号链接目标）
  real=$(readlink -f "$src"); cp -a "$real" "$DEST/lib/$(basename "$real")"
  echo "  lib/$(basename "$l") + $(basename "$real")"
done
ls -l "$DEST/sbin" "$DEST/lib" | sed -n '1,12p'
# 真跑一次 --help：qemu-user-static 在宿主就能验证动态链接是否闭合
if command -v qemu-aarch64-static >/dev/null; then
  QEMU_LD_PREFIX="$DEST" qemu-aarch64-static "$DEST/sbin/mke2fs" -V 2>&1 | head -2 || true
fi
