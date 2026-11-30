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
OUT=${OUT:-$SRC/build/install/initramfs-root.cpio.gz}
KREL=${KREL:-6.1.0-50-amd64}
KMOD=${KMOD:-/home/user/agentos/rootfs/lib/modules}

[ -x "$SRC/build/agent-init-static" ] || { echo "缺 build/agent-init-static（先 make init）"; exit 1; }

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
MODLIST=$(python3 - "$KMOD/$KREL/modules.dep" <<'PYEOF'
import sys
want = """drivers/input/evdev
drivers/input/misc/uinput
drivers/hid/hid
drivers/hid/hid-generic
drivers/hid/usbhid/usbhid
drivers/usb/host/xhci-hcd
drivers/usb/host/xhci-pci
drivers/usb/host/ehci-hcd
drivers/usb/host/ehci-pci
drivers/ata/libata
drivers/ata/libahci
drivers/ata/ahci
drivers/ata/ata_piix
drivers/ata/ata_generic
drivers/scsi/sd_mod
drivers/usb/storage/usb-storage
drivers/usb/storage/uas
drivers/virtio/virtio_pci
drivers/virtio/virtio_pci_modern_dev
drivers/virtio/virtio_pci_legacy_dev
drivers/block/virtio_blk
drivers/nvme/host/nvme-core
drivers/nvme/host/nvme
drivers/scsi/sr_mod
drivers/cdrom/cdrom
fs/isofs/isofs
fs/fat/fat
fs/fat/vfat
fs/nls/nls_utf8
fs/nls/nls_cp437
fs/squashfs/squashfs
lib/libcrc32c
crypto/crc32c_generic
crypto/crc32_generic
arch/x86/crypto/crc32c-intel
fs/mbcache
fs/jbd2/jbd2
fs/ext4/ext4
drivers/block/loop
drivers/net/ethernet/intel/e1000/e1000
drivers/net/ethernet/intel/e1000e/e1000e
drivers/net/ethernet/intel/igb/igb
drivers/net/ethernet/intel/ixgbe/ixgbe
drivers/net/ethernet/realtek/r8169
drivers/net/ethernet/realtek/8139too
drivers/net/virtio_net
drivers/net/ethernet/amazon/ena/ena
drivers/net/hyperv/hv_netvsc
drivers/net/usb/usbnet""".split()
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
echo "  模块 $(sudo find "$TINY/lib/modules" -name '*.ko' | wc -l) 个"

echo "[4/4] 打包"
mkdir -p "$(dirname "$OUT")"
if command -v cpio >/dev/null; then
  ( cd "$TINY" && sudo find . -print0 | cpio --null -o --format=newc 2>/dev/null | gzip -9 ) > "$OUT"
else
  sudo python3 "$SRC/scripts/cpio.py" mk "$TINY" "$OUT" >/dev/null
fi
ls -lh "$OUT" | awk '{print "  initrd", $5, $9}'
