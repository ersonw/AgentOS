#!/usr/bin/env bash
# 05b-tiny-initramfs.sh — 极简可启动镜像：busybox + payload（引擎/后端/字体）+ 模型 + agent-init
#
# 镜像里的布局就是正式安装后的布局：/opt/agentos/{bin,lib/backends,share}
# 只装「跑得起来的那几十 MB」，不依赖任何磁盘挂载 —— 加电即进对话框。
set -euo pipefail

SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO=/home/user/agentos
PAYLOAD=${PAYLOAD:-$SRC/build/payload}
MODEL=${MODEL:-$AGO/models/qwen2.5-1.5b-instruct-q4_k_m.gguf}
TINY=${TINY:-/tmp/ago-tiny}
OUT=${OUT:-$AGO/agentos-tiny.cpio.gz}

# 打包器：系统 cpio 优先，没有就用自带的纯 Python newc 实现（这台机器上 cpio 会被回收）
if command -v cpio >/dev/null; then PACKER=cpio; else PACKER=python; fi
[ -x "$PAYLOAD/bin/llama-server" ] || { echo "缺 payload：先跑 scripts/06-payload.sh"; exit 1; }

echo "[1/5] 取 busybox（必须静态）"
BB=$(command -v busybox || true)
# 存档的静态 busybox：环境重置后 apt 里已经没有 busybox-static 候选，只能靠这份留底
[ -x /home/user/agentos/busybox-static ] && BB=/home/user/agentos/busybox-static
if [ -z "$BB" ] || ! file "$BB" | grep -q "statically linked"; then
  # 最后兜底：从现有镜像里解出来
  if [ -f "$OUT" ]; then
    mkdir -p /tmp/.bbx && python3 "$SRC/scripts/cpio.py" un "$OUT" /tmp/.bbx >/dev/null 2>&1 || true
    [ -x /tmp/.bbx/bin/busybox ] && BB=/tmp/.bbx/bin/busybox
  fi
fi
[ -x "$BB" ] || { echo "找不到静态 busybox（需手工放置 /home/user/agentos/busybox-static）"; exit 1; }
file "$BB" | grep -q statically || { echo "busybox 不是静态链接"; exit 1; }

echo "[2/5] 搭骨架"
sudo rm -rf "$TINY"
sudo mkdir -p "$TINY"/{bin,dev,proc,sys,tmp,etc,opt/agentos/{bin,share,lib/backends},models}
sudo cp "$BB" "$TINY/bin/busybox"; sudo chmod 755 "$TINY/bin/busybox"
for a in sh ls cat mount umount mkdir ps dmesg sleep echo insmod lsmod reboot poweroff; do
  sudo ln -sf /bin/busybox "$TINY/bin/$a"
done

echo "[3/5] 装 agent-init（静态 PID1）"
sudo ln -sf /opt/agentos/bin/agent-init "$TINY/init"

echo "[4/5] 装 payload（引擎 + 全部后端变体 + 字体词表）"
sudo cp -a "$PAYLOAD/bin/." "$TINY/opt/agentos/bin/"
sudo cp -a "$PAYLOAD/share/." "$TINY/opt/agentos/share/"
sudo cp -a "$PAYLOAD/lib/." "$TINY/opt/agentos/lib/" 2>/dev/null || true
# 关键顺序：payload/bin 里也有一份 agent-init，必须先拷 payload 再装 PID1，
# 否则鲜活编译出来的 PID1 会被 payload 里的旧副本覆盖（本轮两次探针"没印出来"的真因）
sudo install -m 755 "$SRC/build/agent-init-static" "$TINY/opt/agentos/bin/agent-init"
cmp -s "$SRC/build/agent-init-static" "$TINY/opt/agentos/bin/agent-init" || { echo "装进镜像的 agent-init 与 build 产物不一致"; exit 1; }

# glibc：llama-server 是动态链接，init 自己是静态的
for so in $(ldd "$PAYLOAD/bin/llama-server" 2>/dev/null | grep -oE '/[^ ()]+' | sort -u || true); do
  [ -e "$so" ] || continue
  sudo mkdir -p "$TINY$(dirname "$so")"
  sudo cp -L "$so" "$TINY$so"
done
sudo mkdir -p "$TINY/lib64"
sudo cp -L /lib64/ld-linux-x86-64.so.2 "$TINY/lib64/" 2>/dev/null || \
sudo cp -L /lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 "$TINY/lib/" 2>/dev/null || true

# 内核模块：只挑键盘/显示链路要用的几个（Debian 里它们是 =m）
KREL=${KREL:-6.1.0-50-amd64}
KMOD=${KMOD:-/home/user/agentos/rootfs/lib/modules}
if [ -d "$KMOD/$KREL" ]; then
  echo "装内核模块（依赖按 modules.dep 闭合，不靠手写顺序）"
  # 需要的模块（顶层），依赖闭包由 python 读 modules.dep 算出来，缺一个 insmod 就 unknown symbol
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
fs/squashfs/squashfs
drivers/block/loop""".split()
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
  sudo mkdir -p "$TINY/sys"; echo "  模块 $(sudo find "$TINY/lib/modules" -name '*.ko' | wc -l) 个"
fi

if [ -f "$MODEL" ]; then
  echo "[5/5] 塞模型 $(basename "$MODEL")（$(du -h "$MODEL" | cut -f1)）"
  sudo cp "$MODEL" "$TINY/models/"
else
  echo "[5/5] 未找到模型 $MODEL（镜像里将出现『缺模型』提示）"
fi

if [ "$PACKER" = cpio ]; then
  ( cd "$TINY" && sudo find . -print0 | cpio --null -o --format=newc 2>/dev/null | gzip -1 ) > "$OUT"
else
  echo "  用 scripts/cpio.py 打包（系统 cpio 不可用）"
  sudo python3 "$SRC/scripts/cpio.py" mk "$TINY" "$OUT" >/dev/null
fi
[ "$(stat -c%s "$OUT")" -gt 100000000 ] || { echo "镜像异常小（$(stat -c%s "$OUT") 字节）"; exit 1; }
ls -lh "$OUT"; sudo du -sh "$TINY"
