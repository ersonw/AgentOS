#!/usr/bin/env bash
# 13-arm64-uefi-disk.sh — 把 arm64 的 squashfs(p2) + 内核 + initrd 装成一个 UEFI 可启动的 GPT 盘
#
# 布局（与 x86 安装器同构，便于以后复用写盘逻辑）：
#   p1  ESP   2048s–133119s  FAT32  64MB   /EFI/BOOT/BOOTAA64.EFI + grub.cfg + vmlinuz + initrd.img + startup.nsh
#   p2  root  133120s 起       squashfs（09-rootfs-squashfs.sh 产出）
#   盘尾不再留 p3：arm64 首版装机只做"能启动、能进对话框"，审计落 p1（init 已能退化处理）
#
# 输入（真实文件，缺哪个报哪个）：
#   build/install-arm64/p2.img                squashfs 根
#   build/install-arm64/initramfs-root.cpio.zst
#   /home/user/agentos/arm64/k/boot/vmlinuz-6.1.0-50-arm64
#   grub arm64-efi 模块目录（Debian grub-efi-arm64-bin 解包所得）
# 产出：
#   build/install-arm64/agentos-arm64.img     UEFI 盘（-drive if=virtio 直启）
#   build/install-arm64/BOOTAA64.EFI          自建 EFI 引导（grub-mkimage 生成）
#
# 注意：AAVMF 的 QEMU_EFI.fd 只有 2MB，但 QEMU virt 的 pflash 要求 64MB，
#       code.fd/vars.fd 必须 truncate 到 64M，否则 qemu 报
#       "device requires 67108864 bytes, block backend provides 2097152 bytes"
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
P2=${P2:-$OUT/p2.img}
INITRD=${INITRD:-$OUT/initramfs-root.cpio.zst}
MODDIR=${MODDIR:-/home/user/agentos/grub-arm64/usr/lib/grub/arm64-efi}
FW=${FW:-/usr/share/qemu-efi-aarch64/QEMU_EFI.fd}
ESP_MB=${ESP_MB:-64}
P2_MB_MAX=${P2_MB_MAX:-$(( (600 - 65) ))}
DISK_MB=${DISK_MB:-600}

for f in "$K" "$P2" "$INITRD"; do [ -e "$f" ] || { echo "缺 $f"; exit 1; }; done
[ -d "$MODDIR" ] || { echo "缺 grub arm64-efi 模块目录 $MODDIR"; exit 1; }

echo "[1/4] 生成 BOOTAA64.EFI"
# arm64 模块集里没有 efi_uga/video_bochs/video_cirrus，带上会直接报 cannot open xxx.mod
grub-mkimage -O arm64-efi -d "$MODDIR" -p /EFI/BOOT -o "$OUT/BOOTAA64.EFI" \
  efi_gop all_video part_gpt part_msdos fat ext2 normal linux configfile serial terminfo
file "$OUT/BOOTAA64.EFI"

echo "[2/4] 造 ESP（${ESP_MB}MB FAT32）+ grub.cfg"
rm -rf "$OUT/espdir" "$OUT/esp.img"
truncate -s "${ESP_MB}M" "$OUT/esp.img"
mkfs.vfat -F32 -n AGENTOSESP "$OUT/esp.img" >/dev/null
mkdir -p "$OUT/espdir/EFI/BOOT"
cp "$OUT/BOOTAA64.EFI" "$OUT/espdir/EFI/BOOT/BOOTAA64.EFI"
cp "$K" "$OUT/espdir/vmlinuz-$KREL"
cp "$INITRD" "$OUT/espdir/initrd.img"
# root=/dev/vda2 直接给分区号：给 /dev/vda（整盘）init 只能扫分区再判定 squashfs
cat > "$OUT/espdir/EFI/BOOT/grub.cfg" <<EOF
set timeout=3
set default=0
menuentry "AgentOS arm64 (squashfs root)" {
  linux /vmlinuz-$KREL console=ttyAMA0 root=/dev/vda2 rootfstype=squashfs rootwait
  initrd /initrd.img
}
EOF
# 有些 arm64 UEFI（实测 QEMU AAVMF）在空 NVRAM 下会先报
# Boot0002 "UEFI Misc Device" Not Found，然后掉进 EFI Internal Shell；
# 它不会自动尝试 \EFI\BOOT\BOOTAA64.EFI，但会自动执行 ESP 根目录的 startup.nsh。
# 这里加一个相对路径启动脚本作为兜底：正常固件直接走 BOOTAA64.EFI，不受影响；
# 掉 Shell 的固件也能在 5 秒倒计时后自动进 GRUB，不需要人工敲 fs0:。
cat > "$OUT/espdir/startup.nsh" <<'EOF'
@echo -off
\EFI\BOOT\BOOTAA64.EFI
EOF
(cd "$OUT/espdir" && MTOOLS_SKIP_CHECK=1 mcopy -s -i "$OUT/esp.img" EFI "vmlinuz-$KREL" initrd.img startup.nsh ::/)
MTOOLS_SKIP_CHECK=1 mdir -i "$OUT/esp.img" ::/ | tail -3

echo "[3/4] 组 GPT 盘（p1 ESP + p2 squashfs + p3 审计数据盘）"
P2SZ=$(stat -c %s "$P2")
ESP_END=$(( 2048 + ESP_MB * 2048 ))
# p2 从 ESP 结束后 1MB 对齐处开始（与 x86 p2 LBA 133120 的规则一致：ESP 64MB 时正好 133120s）
P2_START=$ESP_END
P2_END=$(( P2_START + (P2SZ + 511) / 512 ))
# p3：1.5GB ext4，给 /var/agent（审计/状态/模型持久化）。没有它 init 会把 p1 FAT32 当 /var/agent 并警告非持久。
# E290 实测：此前 64MB 数据盘让 arm64 的 /model add hf 1 被空间预检直接拒绝（469MB 模型只剩 55MB），
# 而 arm64 发布盘声称可直接 dd；模型目录和审计共用同一分区，必须按可下载模型留足空间。
P3_MB=${P3_MB:-1536}
P3_START=$(( P2_END + 2048 ))
P3_END=$(( P3_START + P3_MB * 2048 ))
DISK_SECTORS=$(( P3_END + 2048 ))
rm -f "$OUT/p3.img" "$OUT/agentos-arm64.img"
truncate -s "${P3_MB}M" "$OUT/p3.img"
mkfs.ext4 -q -F -L AGENTDATA -O ^has_journal "$OUT/p3.img" >/dev/null
truncate -s $(( DISK_SECTORS * 512 )) "$OUT/agentos-arm64.img"
parted -s "$OUT/agentos-arm64.img" mklabel gpt \
  mkpart ESP fat32 2048s $((ESP_END - 1))s set 1 esp on \
  mkpart root $((P2_START))s $((P2_END - 1))s \
  mkpart data $((P3_START))s $((P3_END - 1))s
dd_sect "$OUT/esp.img" "$OUT/agentos-arm64.img" 2048
dd_sect "$P2" "$OUT/agentos-arm64.img" "$P2_START"
dd_sect "$OUT/p3.img" "$OUT/agentos-arm64.img" "$P3_START"
parted -s "$OUT/agentos-arm64.img" unit s print | sed -n '1,9p'

echo "[4/4] 固件 pflash（2MB QEMU_EFI.fd → 64MB）"
[ -e "$FW" ] || { echo "缺 AAVMF 固件 $FW（apt install qemu-efi-aarch64）"; exit 1; }
truncate -s 64M "$OUT/code.fd"; cp "$FW" /tmp/.ago-fw.bin; truncate -s 64M /tmp/.ago-fw.bin
mv /tmp/.ago-fw.bin "$OUT/code.fd"; : > "$OUT/vars.fd"; truncate -s 64M "$OUT/vars.fd"
ls -lh "$OUT/agentos-arm64.img" "$OUT/code.fd" "$OUT/vars.fd" | awk '{print $5, $9}'

echo "启动：qemu-system-aarch64 -M virt -cpu cortex-a72 -m 1536 -smp 2 \\"
echo "  -drive if=pflash,format=raw,file=$OUT/code.fd,readonly=on -drive if=pflash,format=raw,file=$OUT/vars.fd \\"
echo "  -drive file=$OUT/agentos-arm64.img,format=raw,if=virtio,snapshot=on \\"
echo "  -device virtio-gpu-pci -device qemu-xhci -device usb-kbd"
