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
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
ARCH=${ARCH:-x86_64}
case "$ARCH" in
  x86_64)  KREL_DEF=6.1.0-50-amd64; EFI_NAME=BOOTX64.EFI;  EFI_FMT=x86_64-efi; ;;
  aarch64) KREL_DEF=6.1.0-50-arm64; EFI_NAME=BOOTAA64.EFI; EFI_FMT=arm64-efi; ;;
  *) echo "不支持的 ARCH=$ARCH"; exit 1;;
esac
KERNEL=${KERNEL:-$AGO_ROOT/rootfs/boot/vmlinuz-$KREL_DEF}
INITRD=${INITRD:-$(ls $SRC/build/install/initramfs-root.cpio.zst 2>/dev/null || echo $SRC/build/install/initramfs-root.cpio.gz)}   # 磁盘形态只放引导件（05c），不再塞模型
OUTDIR=${OUTDIR:-$SRC/build/install}
P1_MB=${P1_MB:-64}           # 只放引导件：内核 8MB + initrd 十几 MB + GRUB 模块；系统本体在 p2（09）
# E308：zstd initrd 约 26MB 时 64MB 够；gzip fallback 约 48MB，再加内核 8MB 与
# x86 GRUB 两套模块 15MB 就超过 64MB（mcopy 直接 "Disk full"）。按实际资产给 p1 一个
# 下限，显式更大的 P1_MB 仍然优先；安装器的 p1/p2 几何是从 p1.img 实测大小算的，不写死。
KERNEL_MB=$(( ($(stat -c%s "$KERNEL") + 1048575) / 1048576 ))
INITRD_MB=$(( ($(stat -c%s "$INITRD") + 1048575) / 1048576 ))
GRUB_MB=0
# 本机把 arm64 模块目录做成指向 /home/user/agentos/grub-arm64/... 的软链时，
# du -sm 会把软链本身算成 0MB，p1 就被估小、mcopy 又报 Disk full。这里跟随软链。
for d in "/usr/lib/grub/$EFI_FMT"; do
  [ -d "$d" ] && GRUB_MB=$((GRUB_MB + $(du -smL "$d" | cut -f1)))
done
[ "$ARCH" = x86_64 ] && GRUB_MB=$((GRUB_MB + $(du -smL /usr/lib/grub/i386-pc | cut -f1)))
P1_NEED=$((KERNEL_MB + INITRD_MB + GRUB_MB + 8))
if [ "$P1_MB" -lt "$P1_NEED" ]; then
  echo "  p1 自动放大：${P1_MB}MB -> ${P1_NEED}MB（kernel ${KERNEL_MB} + initrd ${INITRD_MB} + GRUB ${GRUB_MB} + 8 余量）"
  P1_MB=$P1_NEED
fi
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
# 串口名是架构事实：x86 的 8250 是 ttyS0，arm64 QEMU virt/多数服务器是 ttyAMA0。
# 旧模板两架构都写 ttyS0，arm64 装出来的盘会完全没有串口日志。
case "$ARCH" in
  x86_64)
    SERIAL_CONSOLE=ttyS0
    # x86 的 GRUB serial 对 com0/8250 有效，保留串口输入输出，服务器无显示器也能选菜单。
    SERIAL_SETUP="serial --unit=0 --speed=115200
terminal_input console serial
terminal_output console serial"
    ;;
  aarch64)
    SERIAL_CONSOLE=ttyAMA0
    # arm64 的 GRUB serial 模块只实现 com0（8250/ISA），没有 PL011；QEMU virt 与多数
    # arm64 服务器都没有 com0。写 serial --unit=0 会在每次开机先打印
    # "serial port \`com0' isn't found." 与两条 "terminal \`serial' isn't found."。
    # EFI 控制台本身会被固件重定向到串口，GRUB 菜单仍能在串口看到；内核阶段由
    # console=ttyAMA0 接管。所以 arm64 只显式设 console，不注册不存在的 serial 终端。
    SERIAL_SETUP="terminal_input console
terminal_output console"
    ;;
esac
cat > "$WORK/p1/grub/grub.cfg" <<EOF
set timeout=5
set default=0
${SERIAL_SETUP}

menuentry "AgentOS (standard boot)" {
    set gfxpayload=1024x768x24
    linux /boot/agentos/vmlinuz console=${SERIAL_CONSOLE},115200 quiet
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "AgentOS (safe: force CPU baseline backend)" {
    set gfxpayload=1024x768x24
    linux /boot/agentos/vmlinuz console=${SERIAL_CONSOLE},115200 quiet GGML_BACKEND_PATH=/opt/agentos/lib/backends/base
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "AgentOS (debug: serial shell + verbose engine)" {
    set gfxpayload=1024x768x24
    linux /boot/agentos/vmlinuz console=${SERIAL_CONSOLE},115200 AGO_SHELL=1 AGO_ENGINE_LOG=console AGO_ENGINE_WAIT=1800000
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "AgentOS (keyboard: German)" {
    set gfxpayload=1024x768x24
    linux /boot/agentos/vmlinuz console=${SERIAL_CONSOLE},115200 quiet AGO_KBD_LAYOUT=de
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "AgentOS (keyboard: French)" {
    set gfxpayload=1024x768x24
    linux /boot/agentos/vmlinuz console=${SERIAL_CONSOLE},115200 quiet AGO_KBD_LAYOUT=fr
    initrd /boot/agentos/initramfs.cpio.gz
}
EOF
# arm64 的 AAVMF 在空 NVRAM 下可能先掉进 EFI Internal Shell，自动执行 ESP 根的
# startup.nsh；x86 没这个兜底需求，保持原样。
if [ "$ARCH" = aarch64 ]; then
  printf '@echo -off\n\\EFI\\BOOT\\BOOTAA64.EFI\n' > "$WORK/p1/startup.nsh"
fi

if [ "$ARCH" = x86_64 ]; then
  echo "[2/4] GRUB 两段（BIOS core.img + EFI BOOTX64.EFI），都用同一个内嵌 config"
else
  echo "[2/4] GRUB EFI（$EFI_NAME），用同一个内嵌 config"
fi
# 内嵌 config 不写死 (hd0,msdos1)：按文件搜索分区，换机器/换插口都能找到自己
cat > "$WORK/embed.cfg" <<'EOF'
search --file --no-floppy --set=root /grub/grub.cfg
set prefix=($root)/grub
normal
EOF
MODS_B="biosdisk part_msdos fat search search_fs_file normal configfile linux all_video serial echo test"
# arm64-efi 没有 efi_uga（13/16 脚本早有同样注释）；把它塞进 arm64 的 grub-mkimage
# 会直接 cannot open ...efi_uga.mod，08 在 07 之前就断掉。双架构共用这一份清单时
# 必须按架构裁剪，而不是让 x86 的模块名把 arm64 构建卡死。
MODS_E="part_gpt part_msdos fat search search_fs_file normal configfile linux all_video serial echo test efi_gop"
[ "$ARCH" = x86_64 ] && MODS_E="$MODS_E efi_uga"
# arm64 没有 legacy BIOS 这一段：只出 BOOTAA64.EFI（GPT/ESP 启动），
# 这也意味着 arm64 目前只能"从 ISO 启动"，装机写盘（需要 GPT+ESP 逻辑）另行实现。
if [ "$ARCH" = x86_64 ]; then
  grub-mkimage -O i386-pc -p /grub -c "$WORK/embed.cfg" -o "$OUTDIR/core.img" $MODS_B
  cp /usr/lib/grub/i386-pc/boot.img "$OUTDIR/boot.img"
  ls -l "$OUTDIR/core.img" | awk '{print "  core.img", $5, "B"}'
  # core.img 必须塞得进 MBR 之后、第一个分区之前的空档（LBA 1..2047 = 1MB）
  [ "$(stat -c%s "$OUTDIR/core.img")" -le $((2047*512)) ] || { echo "core.img 超过 MBR 空档"; exit 1; }
fi
grub-mkimage -O "$EFI_FMT" -p /grub -c "$WORK/embed.cfg" -o "$WORK/p1/EFI/BOOT/$EFI_NAME" $MODS_E
# 07 的 arm64 分支要交给 16-arm64-iso.sh，16 需要独立的 BOOTAA64.EFI 文件；
# 以前 08 只把它写进 p1.img，07 在 x86 的 boot.img/core.img 检查处就断了。
if [ "$ARCH" = aarch64 ]; then
  cp "$WORK/p1/EFI/BOOT/$EFI_NAME" "$OUTDIR/BOOTAA64.EFI"
fi

echo "[3/4] 把文件塞进 FAT"
export MTOOLS_SKIP_CHECK=1
for d in ::/boot ::/boot/agentos ::/grub ::/EFI ::/EFI/BOOT; do mmd -i "$OUTDIR/p1.img" "$d" 2>/dev/null || true; done
mcopy -i "$OUTDIR/p1.img" "$WORK/p1/boot/agentos/vmlinuz" ::/boot/agentos/vmlinuz
mcopy -i "$OUTDIR/p1.img" "$WORK/p1/boot/agentos/initramfs.cpio.gz" ::/boot/agentos/initramfs.cpio.gz
mcopy -i "$OUTDIR/p1.img" "$WORK/p1/grub/grub.cfg" ::/grub/grub.cfg
mcopy -i "$OUTDIR/p1.img" "$WORK/p1/EFI/BOOT/$EFI_NAME" "::/EFI/BOOT/$EFI_NAME"
if [ "$ARCH" = aarch64 ]; then
  mcopy -i "$OUTDIR/p1.img" "$WORK/p1/startup.nsh" ::/startup.nsh
fi

# GRUB 模块目录一并铺进分区：EFI 下 `linux` 会自动去 $prefix/x86_64-efi/linuxefi.mod
# 拉模块（UEFI 实测就报过 "file /grub/x86_64-efi/linuxefi.mod not found"），
# BIOS 侧同理需要 /grub/i386-pc/*.mod。grub-install 本来就是这么装的。
mkdir -p "$WORK/p1/grub"
cp -r "/usr/lib/grub/$EFI_FMT" "$WORK/p1/grub/"
[ "$ARCH" = x86_64 ] && cp -r /usr/lib/grub/i386-pc "$WORK/p1/grub/"
mcopy -s -i "$OUTDIR/p1.img" "$WORK/p1/grub/$EFI_FMT" ::/grub/
[ "$ARCH" = x86_64 ] && mcopy -s -i "$OUTDIR/p1.img" "$WORK/p1/grub/i386-pc" ::/grub/ || true

echo "[4/4] 自检（mdir 列分区里的文件）"
mdir -i "$OUTDIR/p1.img" ::/boot/agentos 2>/dev/null | sed -n '2,5p'
mdir -i "$OUTDIR/p1.img" ::/EFI/BOOT 2>/dev/null | sed -n '2,4p'
mdir -i "$OUTDIR/p1.img" ::/grub 2>/dev/null | sed -n '2,4p'
ls -lh "$OUTDIR/p1.img" | awk '{print "  p1.img", $5}'
echo "完成：$OUTDIR  （p1 起始 LBA 2048；p2 由 09-rootfs-squashfs.sh 产出，起始 LBA 由安装器按 p1 大小对齐算出）"
[ -f "$OUTDIR/p2.img" ] || echo "  注意：还没有 p2.img（先跑 scripts/09-rootfs-squashfs.sh），安装器会因资产不全拒装"
