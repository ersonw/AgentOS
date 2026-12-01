#!/usr/bin/env bash
# 14-arm64-installer.sh — 造 arm64 的"安装盘"（GPT: ESP 引导 + FAT32 资产分区）
#
# 之前 arm64 只能由宿主 13 脚本直接造盘（"我替你装好一块盘"），物理机上没法自己装。
# 这张盘解决的是"从介质启动 → 装到任意一块盘"：
#   p1 ESP   64MB FAT32：BOOTAA64.EFI + grub.cfg + vmlinuz + initrd.img（initrd 带装机代码）
#   p2 资产   FAT32    ：boot/install/{p1.img,p2.img} → 安装器 mount vfat 后原样铺到目标盘
# 目标盘的分区表/校验全部由 src/install.c 的 install_gpt() 在 guest 内完成（不在宿主预生成）。
#
# 输入（缺哪个报哪个）：
#   build/install-arm64/{esp.img,p2.img,initramfs-root.cpio.zst,BOOTAA64.EFI}
#   /home/user/agentos/arm64/k/boot/vmlinuz-6.1.0-50-arm64
# 产出：
#   build/install-arm64/arm64-installer.img
set -euo pipefail

# 第七十八轮：1.1GB 的 p2 用 bs=512 写要 7 分钟（实测），bs=1M 只要几秒。
# 只有偏移是 1MB 整倍数才换块大小，否则保持 512（seek 单位跟着 bs 走，不能只改 bs）。
dd_sect() {  # $1=源 $2=目标 $3=目标内偏移(扇区)
  local src=$1 dst=$2 seek=$3
  if (( seek % 2048 == 0 )); then
    dd if="$src" of="$dst" bs=1M seek=$(( seek / 2048 )) conv=notrunc status=none
  else
    dd if="$src" of="$dst" bs=512 seek="$seek" conv=notrunc status=none
  fi
}
SRC=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-$SRC/build/install-arm64}
KREL=${KREL:-6.1.0-50-arm64}
K=${K:-/home/user/agentos/arm64/k/boot/vmlinuz-$KREL}
ESP_SRC=${ESP_SRC:-$OUT/esp.img}        # 装好后系统自己的 ESP（13 脚本产出）
P2=${P2:-$OUT/p2.img}
INITRD=${INITRD:-$OUT/initramfs-root.cpio.zst}
BOOTEFI=${BOOTEFI:-$OUT/BOOTAA64.EFI}
ESP_MB=${ESP_MB:-64}
PAYLOAD_SLACK_MB=${PAYLOAD_SLACK_MB:-24}
IMG=${IMG:-$OUT/arm64-installer.img}
WORK=${WORK:-/tmp/ago-inst-arm64}

for f in "$K" "$ESP_SRC" "$P2" "$INITRD" "$BOOTEFI"; do [ -e "$f" ] || { echo "缺 $f"; exit 1; }; done

echo "[1/4] 造安装盘自己的 ESP（${ESP_MB}MB）"
rm -rf "$WORK"; mkdir -p "$WORK/esp/EFI/BOOT"
truncate -s "${ESP_MB}M" "$WORK/esp.img"
mkfs.vfat -F32 -n AGENTBOOT "$WORK/esp.img" >/dev/null
cp "$BOOTEFI" "$WORK/esp/EFI/BOOT/BOOTAA64.EFI"
cp "$K" "$WORK/esp/vmlinuz-$KREL"
cp "$INITRD" "$WORK/esp/initrd.img"
# 菜单只留"装到磁盘"：安装盘上的其它入口（直接跑系统）会让人误以为已经装好
cat > "$WORK/esp/EFI/BOOT/grub.cfg" <<EOF
set timeout=3
set default=0
menuentry "Install AgentOS (arm64) to disk" {
  linux /vmlinuz-$KREL console=ttyAMA0 quiet AGO_INSTALL=auto
  initrd /initrd.img
}
menuentry "Reinstall AgentOS (arm64) — WIPE TARGET DISK" {
  linux /vmlinuz-$KREL console=ttyAMA0 quiet AGO_INSTALL=auto AGO_INSTALL_FORCE=1
  initrd /initrd.img
}
EOF
(cd "$WORK/esp" && MTOOLS_SKIP_CHECK=1 mcopy -s -i "$WORK/esp.img" EFI "vmlinuz-$KREL" initrd.img ::/)
MTOOLS_SKIP_CHECK=1 mdir -i "$WORK/esp.img" ::/ | tail -3

echo "[2/4] 造资产分区（FAT32，放 p1.img/p2.img）"
ESPSZ=$(stat -c %s "$ESP_SRC"); P2SZ=$(stat -c %s "$P2")
NEEDMB=$(( (ESPSZ + P2SZ) / 1048576 + PAYLOAD_SLACK_MB ))
mkdir -p "$WORK/pay/boot/install"
cp "$ESP_SRC" "$WORK/pay/boot/install/p1.img"
cp "$P2"      "$WORK/pay/boot/install/p2.img"
ls -l "$WORK/pay/boot/install/" | awk 'NR>1{print "  ", $5, $9}'
truncate -s "${NEEDMB}M" "$WORK/pay.img"
mkfs.vfat -F32 -n AGENTASSET "$WORK/pay.img" >/dev/null
(cd "$WORK/pay" && MTOOLS_SKIP_CHECK=1 mcopy -s -i "$WORK/pay.img" boot ::/)
MTOOLS_SKIP_CHECK=1 mdir -i "$WORK/pay.img" ::/boot/install | tail -4
# 回读校验：资产必须在 FAT 里、大小与源一致（不靠 mcopy 的返回值）
for f in p1.img p2.img; do
  MTOOLS_SKIP_CHECK=1 mcopy -o -i "$WORK/pay.img" "::/boot/install/$f" "$WORK/chk-$f"
  cmp -s "$WORK/chk-$f" "$WORK/pay/boot/install/$f" || { echo "!! 资产分区里 $f 与源不一致"; exit 1; }
  echo "  校验 ok：$f $(stat -c %s "$WORK/chk-$f") B"
done

echo "[3/4] 组 GPT 安装盘（p1 ESP + p2 资产）"
ESPEND=$(( 2048 + ESP_MB * 2048 ))
P2START=$ESPEND
P2END=$(( P2START + NEEDMB * 2048 ))
TOTAL=$(( P2END + 2048 ))
rm -f "$IMG"
truncate -s $(( TOTAL * 512 )) "$IMG"
parted -s "$IMG" mklabel gpt \
  mkpart ESP fat32 2048s $((ESPEND - 1))s set 1 esp on \
  mkpart assets $((P2START))s $((P2END - 1))s
dd_sect "$WORK/esp.img" "$IMG" 2048
dd_sect "$WORK/pay.img" "$IMG" "$P2START"
parted -s "$IMG" unit s print | sed -n '1,8p'

echo "[4/4] 完成"
ls -lh "$IMG" | awk '{print "  安装盘", $5, $9}'
cat <<EOF
启动（安装盘 = vda，目标空盘 = vdb；raw 必须放 /tmp）：
  qemu-system-aarch64 -M virt -cpu cortex-a72 -m 2048 -smp 2 \\
    -drive if=pflash,format=raw,file=$OUT/code.fd,readonly=on \\
    -drive if=pflash,format=raw,file=$OUT/vars.fd \\
    -drive file=$IMG,format=raw,if=virtio,snapshot=on \\
    -drive file=/tmp/ago-target.img,format=raw,if=virtio \\
    -device virtio-gpu-pci -device qemu-xhci -device usb-kbd -display none \\
    -serial file:<abs>.log -monitor unix:/tmp/mr-inst.sock,server,nowait
EOF
