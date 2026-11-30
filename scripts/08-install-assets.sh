#!/usr/bin/env bash
# 08-install-assets.sh — 造"安装器要写进磁盘的原料"
#
# 之前的 ISO 只能启动，装机还缺真正的一步：把系统写到磁盘上，并让磁盘自己能开机。
# 这台机器的 initramfs 里没有 mkfs/grub-install（guest 只有 busybox），
# 所以 FAT32 分区镜像与 GRUB 的 boot.img/core.img 全部在宿主上预先造好，
# 安装器（src/install.c）只做"原始块写"：写 MBR、写 core.img、按扇区铺 p1.img。
#
# 产出 build/install/：
#   p1.img      FAT32 分区镜像（/boot/agentos/vmlinuz + initramfs.cpio.gz + EFI/BOOT/BOOTX64.EFI + grub/grub.cfg）
#   boot.img    GRUB 第一段（512B，安装器会补分区表）
#   core.img    GRUB BIOS 第二段（内嵌 config：search + normal）
#   BOOTX64.EFI GRUB EFI（同一套 config）
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
KERNEL=${KERNEL:-/home/user/agentos/rootfs/boot/vmlinuz-6.1.0-50-amd64}
INITRD=${INITRD:-$SRC/build/install/initramfs-root.cpio.gz}   # 磁盘形态只放引导件（05c），不再塞模型
OUTDIR=${OUTDIR:-$SRC/build/install}
P1_MB=${P1_MB:-64}           # 只放引导件：内核 8MB + initrd 十几 MB + GRUB 模块；系统本体在 p2（09）
WORK=/tmp/ago-inst

for b in grub-mkimage mkfs.vfat mcopy; do command -v $b >/dev/null || { echo "缺 $b"; exit 1; }; done
# mkfs.vfat 在 /usr/sbin，普通用户的 PATH 里常常没有
PATH=$PATH:/usr/sbin:/sbin
command -v mkfs.vfat >/dev/null || { echo "缺 mkfs.vfat"; exit 1; }

echo "[1/4] 造 FAT32 分区镜像 p1.img（${P1_MB}MB）"
rm -rf "$WORK"; mkdir -p "$WORK/p1/boot/agentos" "$WORK/p1/EFI/BOOT" "$WORK/p1/grub"
rm -f "$OUTDIR/p1.img"; mkdir -p "$OUTDIR"
dd if=/dev/zero of="$OUTDIR/p1.img" bs=1M count="$P1_MB" status=none
mkfs.vfat -F 32 -n AGENTOS -S 512 "$OUTDIR/p1.img" >/dev/null
cp "$KERNEL" "$WORK/p1/boot/agentos/vmlinuz"
cp "$INITRD" "$WORK/p1/boot/agentos/initramfs.cpio.gz"

# 磁盘上的菜单：与 ISO 同一套（ASCII、gfxpayload、串口），但路径指向分区内文件
cat > "$WORK/p1/grub/grub.cfg" <<'EOF'
set timeout=5
set default=0
serial --unit=0 --speed=115200
terminal_input console serial
terminal_output console serial

menuentry "AgentOS (standard boot)" {
    set gfxpayload=1024x768x24
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "AgentOS (safe: force CPU baseline backend)" {
    set gfxpayload=1024x768x24
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet GGML_BACKEND_PATH=/opt/agentos/lib/backends/base
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "AgentOS (debug: serial shell + verbose engine)" {
    set gfxpayload=1024x768x24
    linux /boot/agentos/vmlinuz console=ttyS0,115200 AGO_SHELL=1 AGO_ENGINE_LOG=console AGO_ENGINE_WAIT=1800000
    initrd /boot/agentos/initramfs.cpio.gz
}
EOF

echo "[2/4] GRUB 两段（BIOS core.img + EFI BOOTX64.EFI），都用同一个内嵌 config"
# 内嵌 config 不写死 (hd0,msdos1)：按文件搜索分区，换机器/换插口都能找到自己
cat > "$WORK/embed.cfg" <<'EOF'
search --file --no-floppy --set=root /grub/grub.cfg
set prefix=($root)/grub
normal
EOF
MODS_B="biosdisk part_msdos fat search search_fs_file normal configfile linux all_video serial echo test"
MODS_E="part_gpt part_msdos fat search search_fs_file normal configfile linux all_video serial echo test efi_gop efi_uga"
grub-mkimage -O i386-pc -p /grub -c "$WORK/embed.cfg" -o "$OUTDIR/core.img" $MODS_B
grub-mkimage -O x86_64-efi -p /grub -c "$WORK/embed.cfg" -o "$WORK/p1/EFI/BOOT/BOOTX64.EFI" $MODS_E
cp /usr/lib/grub/i386-pc/boot.img "$OUTDIR/boot.img"
stat -c '  boot.img %s B / core.img %s B' "$OUTDIR/boot.img"
ls -l "$OUTDIR/core.img" | awk '{print "  core.img", $5, "B"}'
# core.img 必须塞得进 MBR 之后、第一个分区之前的空档（LBA 1..2047 = 1MB）
[ "$(stat -c%s "$OUTDIR/core.img")" -le $((2047*512)) ] || { echo "core.img 超过 MBR 空档"; exit 1; }

echo "[3/4] 把文件塞进 FAT"
export MTOOLS_SKIP_CHECK=1
for d in ::/boot ::/boot/agentos ::/grub ::/EFI ::/EFI/BOOT; do mmd -i "$OUTDIR/p1.img" "$d" 2>/dev/null || true; done
mcopy -i "$OUTDIR/p1.img" "$WORK/p1/boot/agentos/vmlinuz" ::/boot/agentos/vmlinuz
mcopy -i "$OUTDIR/p1.img" "$WORK/p1/boot/agentos/initramfs.cpio.gz" ::/boot/agentos/initramfs.cpio.gz
mcopy -i "$OUTDIR/p1.img" "$WORK/p1/grub/grub.cfg" ::/grub/grub.cfg
mcopy -i "$OUTDIR/p1.img" "$WORK/p1/EFI/BOOT/BOOTX64.EFI" ::/EFI/BOOT/BOOTX64.EFI

# GRUB 模块目录一并铺进分区：EFI 下 `linux` 会自动去 $prefix/x86_64-efi/linuxefi.mod
# 拉模块（UEFI 实测就报过 "file /grub/x86_64-efi/linuxefi.mod not found"），
# BIOS 侧同理需要 /grub/i386-pc/*.mod。grub-install 本来就是这么装的。
mkdir -p "$WORK/p1/grub"
cp -r /usr/lib/grub/x86_64-efi "$WORK/p1/grub/"
cp -r /usr/lib/grub/i386-pc "$WORK/p1/grub/"
mcopy -s -i "$OUTDIR/p1.img" "$WORK/p1/grub/x86_64-efi" ::/grub/
mcopy -s -i "$OUTDIR/p1.img" "$WORK/p1/grub/i386-pc" ::/grub/

echo "[4/4] 自检（mdir 列分区里的文件）"
mdir -i "$OUTDIR/p1.img" ::/boot/agentos 2>/dev/null | sed -n '2,5p'
mdir -i "$OUTDIR/p1.img" ::/EFI/BOOT 2>/dev/null | sed -n '2,4p'
mdir -i "$OUTDIR/p1.img" ::/grub 2>/dev/null | sed -n '2,4p'
ls -lh "$OUTDIR/p1.img" | awk '{print "  p1.img", $5}'
echo "完成：$OUTDIR  （p1 起始 LBA 2048；p2 由 09-rootfs-squashfs.sh 产出，起始 LBA 由安装器按 p1 大小对齐算出）"
[ -f "$OUTDIR/p2.img" ] || echo "  注意：还没有 p2.img（先跑 scripts/09-rootfs-squashfs.sh），安装器会因资产不全拒装"
