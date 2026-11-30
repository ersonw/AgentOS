#!/usr/bin/env bash
# vendor-kernel-arm64.sh — 拉一套 aarch64 内核 + 模块子集 + 静态 busybox，摆成 vendor/kernel-arm64
#
# 为什么不在仓库里放 arm64 二进制：内核包 57MB，进 git 只会把 clone 变慢。
# CI 每次从 Debian 官方源取（无签名依赖、无 sudo、可在任意架构上跑），
# 产物布局与 vendor/kernel 完全一致，于是 ci-inputs/05c/08/07 只需要换 KREL 与目录。
#
# 用法：bash scripts/vendor-kernel-arm64.sh [输出目录]
#   KREL 默认 6.1.0-50-arm64（与 x86_64 的 6.1.0-50-amd64 同主版本，行为差异最小）
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:-$SRC/vendor/kernel-arm64}
KREL=${KREL:-6.1.0-50-arm64}
KDIR=${KDIR:-6.1.0-50-arm64}
DEB_URL=${DEB_URL:-http://deb.debian.org/debian/pool/main/l/linux/linux-image-6.1.0-50-arm64-unsigned_6.1.176-1_arm64.deb}
BB_URL=${BB_URL:-http://deb.debian.org/debian/pool/main/b/busybox/busybox-static_1.37.0-6+b10_arm64.deb}
CACHE=${CACHE:-/var/tmp/ago-arm64}

mkdir -p "$CACHE"
for u in "$DEB_URL" "$BB_URL"; do
    f="$CACHE/$(basename "$u")"
    [ -s "$f" ] || { echo "下载 $(basename "$u")"; curl -fsSL -o "$f.tmp" "$u" && mv "$f.tmp" "$f"; }
done

rm -rf "$OUT"; mkdir -p "$OUT"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
dpkg-deb -x "$CACHE/$(basename "$DEB_URL")" "$T/k"
dpkg-deb -x "$CACHE/$(basename "$BB_URL")" "$T/b"

[ -f "$T/k/boot/vmlinuz-$KDIR" ] || { echo "内核 deb 里没有 vmlinuz-$KDIR"; ls "$T/k/boot"; exit 1; }
cp -f "$T/k/boot/vmlinuz-$KDIR" "$OUT/vmlinuz-$KREL"
install -m 755 "$T/b/usr/bin/busybox" "$OUT/busybox"

# Debian 的 kernel deb 不带 modules.dep（那是 depmod 装完才生成的），
# 这里在宿主上跑一次 depmod -b（读 .ko 的 modinfo，与目标架构无关，x86 上也能给 arm64 生成）。
command -v depmod >/dev/null || { echo "缺 depmod（apt install kmod）"; exit 1; }
mkdir -p "$T/m/lib/modules"
cp -a "$T/k/lib/modules/$KDIR" "$T/m/lib/modules/"
depmod -b "$T/m" "$KDIR"

# 模块清单与 05c 的 want 列表一致：只带引导期真正要用的那批
KMOD_WANT="$SRC/scripts/kmod-want.txt" python3 - "$T/m/lib/modules/$KDIR/modules.dep" "$OUT/lib/modules/$KREL" "$T/k/lib/modules/$KDIR" <<'PY'
import os, re, shutil, sys
dep, outmods, srcmods = sys.argv[1:4]
# modules.dep 里的路径是相对的（kernel/fs/squashfs/squashfs.ko），x86 上是 ./kernel/...，
# 两种都要匹配，否则静默出现 modules: 0（本轮踩过）
wantp = os.environ.get("KMOD_WANT", "")
wantlist = [l.strip() for l in open(wantp).read().splitlines() if l.strip()] if wantp and os.path.exists(wantp) else []
def match(m):
    base = m.rsplit("/", 1)[-1].replace(".ko", "").replace(".ko.xz", "").replace(".ko.gz", "")
    return any(w.rsplit("/", 1)[-1] == base for w in wantlist)
want_pat = re.compile(r"^(?:\./)?(?:kernel/(?:fs/(?:squashfs|ext4|overlayfs|fat|nls)|"
                      r"drivers/(?:virtio|block/(?:virtio_blk|loop)|ata|scsi|nvme|"
                      r"usb/(?:core|host|hid)|hid|input|net|gpu/drm|video|tty|"
                      r"firmware|acpi|pci|parport)|"
                      r"lib/(?:crc|zstd|lz4|xz|raid6|libcrc)|"
                      r"arch/(?:x86|arm64))/)")
lines = open(dep).read().splitlines()
mods = {l.split(":")[0].strip(): l.split(":", 1)[1].split() for l in lines if ":" in l}
keep, todo = set(), ([m for m in mods if match(m)] if wantlist else [m for m in mods if want_pat.search(m)])
while todo:
    m = todo.pop()
    if m in keep: continue
    keep.add(m)
    todo += [d for d in mods.get(m, []) if d not in keep]
for m in sorted(keep):
    s = os.path.join(srcmods, m)
    d = os.path.join(outmods, m)
    os.makedirs(os.path.dirname(d), exist_ok=True)
    if os.path.exists(s): shutil.copy2(s, d)
os.makedirs(outmods, exist_ok=True)
# modules.dep 只留保留下来的条目，否则 depmod 式的顺序加载会指向不存在的文件
with open(os.path.join(outmods, "modules.dep"), "w") as f:
    for m in sorted(keep):
        if m in mods:
            f.write(m + ": " + " ".join(x for x in mods[m] if x in keep) + "\n")
print("modules:", len(keep))
PY
( cd "$OUT" && find . -name '*.ko*' | wc -l | xargs echo "ko files:" )
du -sh "$OUT"
file "$OUT/vmlinuz-$KREL" | cut -c1-90
file "$OUT/busybox" | cut -c1-70
