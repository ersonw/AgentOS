#!/usr/bin/env bash
# 05c-root-initrd.sh — "真发行版形态"的引导 initrd：只放引导期必需的东西
#
# 磁盘上的系统不再是"内核 + 553MB initramfs"，而是：
#   p1 FAT32  : /boot/agentos/{vmlinuz, initramfs.cpio.gz} + GRUB
#   p2 squashfs: 真根文件系统（/opt/agentos 引擎、/models 模型、/init、/bin/busybox）
# 内核 cmdline 带 root=/dev/vda2 rootfstype=squashfs，但内核不会自己在 initramfs 场景挂根：
# initramfs 里有 /init 时内核只跑 /init（不调 prepare_namespace），所以由 /init 自己
# 挂 p2、搬 dev/proc/sys、chroot 并 exec 磁盘上的 /init —— 即 switch_root 语义（见 src/init.c）。
#
# 因此本镜像只需要：busybox（/init 里的 AGO_SHELL 用 sh）+ 内核模块（含 squashfs/loop/virtio/ata/nvme/usb/evdev）
# + 一份 agent-init 当 /init。体积从 553MB 降到十几 MB，开机不用再把模型整个读进内存。
set -euo pipefail

SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO=/home/user/agentos
TINY=${TINY:-/tmp/ago-initrd}
if command -v zstd >/dev/null; then INITRD_EXT=zst; else INITRD_EXT=gz; fi
OUT=${OUT:-$SRC/build/install/initramfs-root.cpio.$INITRD_EXT}
KREL=${KREL:-6.1.0-50-amd64}
KMOD=${KMOD:-/home/user/agentos/rootfs/lib/modules}

[ -x "$SRC/build/agent-init-static" ] || { echo "缺 build/agent-init-static（先 make init）"; exit 1; }
# 架构守卫：交叉编译产物留在同一路径，混进 initrd 后内核 exec 直接 ENOEXEC 掉进 busybox shell
# （本轮实测：aarch64 init 塞进 x86 initrd → 启动停在 "/ #"）。这里按 file 的 machine 字段核对。
EXPECT_ARCH=${EXPECT_ARCH:-$(uname -m)}
case "$EXPECT_ARCH" in
  x86_64) PAT="x86-64";;
  aarch64|arm64) PAT="aarch64";;
  *) PAT="$EXPECT_ARCH";;
esac
file "$SRC/build/agent-init-static" | grep -q "$PAT" || {
  echo "init 架构不符：期望 $EXPECT_ARCH，实际 $(file -b "$SRC/build/agent-init-static" | cut -d, -f2)"
  echo "  重新编译：make init CC=gcc（x86_64）或 make init CC=aarch64-linux-gnu-gcc"
  exit 1; }

echo "[1/4] busybox（静态）"
BB=/home/user/agentos/busybox-static
[ -x "$BB" ] && file "$BB" | grep -q statically || { echo "缺静态 busybox"; exit 1; }

echo "[2/4] 骨架 + PID1"
sudo rm -rf "$TINY"
sudo mkdir -p "$TINY"/{bin,dev,proc,sys,tmp,etc,newroot}
sudo cp "$BB" "$TINY/bin/busybox"; sudo chmod 755 "$TINY/bin/busybox"
for a in sh ls cat mount umount mkdir ps dmesg sleep echo insmod lsmod reboot poweroff switch_root; do
  sudo ln -sf /bin/busybox "$TINY/bin/$a"
done
# /init 就是 agent-init 本尊：它负责挂 squashfs 根并 chroot exec 磁盘上的自己
sudo install -m 755 "$SRC/build/agent-init-static" "$TINY/init"
cmp -s "$SRC/build/agent-init-static" "$TINY/init" || { echo "init 与 build 产物不一致"; exit 1; }

echo "[3/4] 内核模块（依赖按 modules.dep 闭合）"
MODLIST=$(SRC_DIR="$SRC" python3 - "$KMOD/$KREL/modules.dep" <<'PYEOF'
import sys
import os
WL = os.environ.get("KMOD_WANT", os.path.join(os.environ.get("SRC_DIR", "."), "scripts", "kmod-want.txt"))
_wl = open(WL).read() if os.path.exists(WL) else ""
want = _wl.split()
if not want:
    sys.stderr.write("缺 scripts/kmod-want.txt（模块清单）\n"); sys.exit(1)

deps = {}
for line in open(sys.argv[1]):
    left, _, right = line.partition(':')
    deps[left.strip()] = right.split()
seen, out = set(), []
def walk(m):
    if m in seen: return
    seen.add(m)
    for d in deps.get(m, []):
        walk(d)
    out.append(m)
for w in want:
    walk('kernel/' + w + '.ko')
print('\n'.join(o[len('kernel/'):] for o in out))
PYEOF
)
for f in $MODLIST; do
  src="$KMOD/$KREL/kernel/$f"
  if [ -f "$src" ]; then
    sudo mkdir -p "$TINY/lib/modules/$KREL/kernel/$(dirname "$f")"
    sudo cp -L "$src" "$TINY/lib/modules/$KREL/kernel/$f"
  else
    echo "  ! 源里没有 $f（跳过）"
  fi
done
sudo cp -L "$KMOD/$KREL/modules.dep" "$TINY/lib/modules/$KREL/" 2>/dev/null || true
# init 与 05c 曾各有一份模块清单，加模块只改一边就会漏加载（本轮 virtio-gpu 就是这么漏的）。
# 把清单本身装进 initrd，init 优先读它，脚本与内核侧从此只有一份事实来源。
sudo cp -L "$SRC/scripts/kmod-want.txt" "$TINY/kmod-want.txt" 2>/dev/null || true

# 字体与拼音表必须跟着 initramfs 走：从 ISO/U 盘直接开机时，机器上根本没有 p2，
# switch_root 找不到 squashfs 就留在 initramfs，若字体只在 p2 里，UI 全黑（本轮实测）。
# 四个文件合计 ~392 KB，压缩后几十 KB，代价可以忽略。
sudo mkdir -p "$TINY/opt/agentos/share"
for f in latin8x16.fnt cjk16.fnt pinyin.tsv charfreq.tsv; do
    [ -f "$SRC/font/$f" ] && sudo cp -L "$SRC/font/$f" "$TINY/opt/agentos/share/$f"
done
# GPU 固件：amdgpu/i915/nouveau 在 initramfs 阶段就 insmod，缺 /lib/firmware 里的 blob 时
# 内核只能报 "Direct firmware load failed" 然后放弃 modeset（真机上就等于没有 fb0、没有 UI）。
# 固件按 /sbin/modinfo -F firmware 声明的名字收集（scripts/05d-firmware.sh），按选定的家族裁剪。
if [ -d "$SRC/build/firmware" ]; then
    n=$(find "$SRC/build/firmware" -type f | wc -l)
    if [ "$n" -gt 0 ]; then
        sudo mkdir -p "$TINY/lib/firmware"
        sudo cp -a "$SRC/build/firmware/." "$TINY/lib/firmware/"
        echo "  固件 $n 个 / $(du -sh "$TINY/lib/firmware" | cut -f1) 已入 initramfs"
    fi
else
    echo "  ! build/firmware 不存在（先跑 scripts/05d-firmware.sh），GPU 真机 modeset 会失败"
fi
echo "  字体 $(sudo ls "$TINY/opt/agentos/share" | wc -l) 个已入 initramfs"
echo "  模块 $(sudo find "$TINY/lib/modules" -name '*.ko' | wc -l) 个"

echo "[4/4] 打包"
mkdir -p "$(dirname "$OUT")"
# 压缩用 zstd：本机内核 CONFIG_RD_ZSTD=y，实测同样内容 zstd -19 比 gzip -9 小、解压快一个量级
# （initrd 已涨到 43MB 量级，解压时间直接决定物理机开机到出对话框的时间）。
if command -v cpio >/dev/null; then
  if command -v zstd >/dev/null; then
    ( cd "$TINY" && sudo find . -print0 | cpio --null -o --format=newc 2>/dev/null | zstd -19 -T0 -q -f -o "$OUT" )
  else
    ( cd "$TINY" && sudo find . -print0 | cpio --null -o --format=newc 2>/dev/null | gzip -9 ) > "$OUT"
  fi
else
  sudo python3 "$SRC/scripts/cpio.py" mk "$TINY" "$OUT" >/dev/null
fi
chmod 644 "$OUT" 2>/dev/null || true
ls -lh "$OUT" | awk '{print "  initrd", $5, $9}'
