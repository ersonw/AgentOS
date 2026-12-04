#!/usr/bin/env bash
# 16-arm64-iso.sh — 打 arm64 UEFI 安装 ISO（El Torito EFI 启动 + ISO 内资产分区）
#
# arm64 之前只有 GPT 磁盘安装盘（14），没有 ISO。这里用与 x86 同构的
# “介质里放 p1.img/p2.img”布局，做一个 UEFI 固件能直接启动的 ISO：
#   EFI 引导镜像：EFI/BOOT/BOOTAA64.EFI + grub.cfg + vmlinuz + initrd.img + startup.nsh
#   ISO 根：boot/install/{p1.img,p2.img}
# 目标盘的 GPT/ESP 写入仍由 guest 内 src/install.c 完成，宿主只预造 p1（ESP）与 p2。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
OUTDIR=${OUTDIR:-$SRC/build/install-arm64}
KREL=${KREL:-6.1.0-50-arm64}
K=${K:-$AGO_ROOT/arm64/k/boot/vmlinuz-$KREL}
P2=${P2:-$OUTDIR/p2.img}
ESP=${ESP:-$OUTDIR/esp.img}
BOOTEFI=${BOOTEFI:-$OUTDIR/BOOTAA64.EFI}
# CI runner 的 grub-efi-arm64-bin 把模块装在 /usr/lib/grub/arm64-efi；
# 本机曾用 Debian 包解包到 /home/user/agentos/grub-arm64。两者都认，缺哪个报哪个。
MODDIR=${MODDIR:-/usr/lib/grub/arm64-efi}
if [ ! -d "$MODDIR" ] && [ -d "$AGO_ROOT/grub-arm64/usr/lib/grub/arm64-efi" ]; then
  MODDIR="$AGO_ROOT/grub-arm64/usr/lib/grub/arm64-efi"
fi
INITRD=${INITRD:-$OUTDIR/initramfs-root.cpio.zst}
OUT=${OUT:-$OUTDIR/AgentOS-arm64-install.iso}
EFI_MB=${EFI_MB:-64}
WORK=${WORK:-/tmp/ago-arm64-iso}

for f in "$K" "$P2" "$ESP" "$BOOTEFI" "$INITRD"; do
  [ -e "$f" ] || { echo "缺 $f"; exit 1; }
done
command -v xorriso >/dev/null || { echo "缺 xorriso"; exit 1; }
command -v mkfs.vfat >/dev/null || { echo "缺 mkfs.vfat"; exit 1; }

echo "[1/5] 造 EFI 启动 FAT 镜像（${EFI_MB}MB，只放 BOOTAA64.EFI）"
rm -rf "$WORK"; mkdir -p "$WORK/efi/EFI/BOOT" "$WORK/iso/boot/agentos" "$WORK/iso/boot/install" "$WORK/iso/EFI/BOOT"
truncate -s "${EFI_MB}M" "$WORK/efi.img"
mkfs.vfat -F32 -n AGENTOSEFI "$WORK/efi.img" >/dev/null
[ -d "$MODDIR" ] || { echo "缺 grub arm64-efi 模块目录 $MODDIR"; exit 1; }
cat > "$WORK/embed.cfg" <<'EOF'
insmod iso9660
search --no-floppy --file --set=root /EFI/BOOT/grub.cfg
set prefix=($root)/EFI/BOOT
configfile $prefix/grub.cfg
EOF
# arm64-efi 没有 efi_uga；iso9660 必须显式带进 EFI，否则 search 看不到 ISO 根
grub-mkimage -O arm64-efi -d "$MODDIR" -p /EFI/BOOT -c "$WORK/embed.cfg"   -o "$WORK/efi/EFI/BOOT/BOOTAA64.EFI"   iso9660 search search_fs_file part_gpt part_msdos fat ext2 normal linux configfile serial all_video
# 同 13：空 NVRAM 的 AAVMF 可能先掉进 EFI Internal Shell，不自动试
# \EFI\BOOT\BOOTAA64.EFI；EFI FAT 根加 startup.nsh 作为兜底。
cat > "$WORK/efi/startup.nsh" <<'EOF'
@echo -off
\EFI\BOOT\BOOTAA64.EFI
EOF
(cd "$WORK/efi" && MTOOLS_SKIP_CHECK=1 mcopy -s -i "$WORK/efi.img" EFI startup.nsh ::/)

echo "[2/5] 放 ISO 根：kernel/initrd/grub.cfg + 安装资产 p1/p2"
cp "$K" "$WORK/iso/boot/agentos/vmlinuz"
cp "$INITRD" "$WORK/iso/boot/agentos/initrd.img"
cat > "$WORK/iso/EFI/BOOT/grub.cfg" <<EOF
set timeout=5
set default=0
menuentry "Install AgentOS (arm64) to disk (wipes target disk)" {
  linux /boot/agentos/vmlinuz console=ttyAMA0 quiet AGO_INSTALL=auto AGO_INSTALL_SRC=/dev/sr0
  initrd /boot/agentos/initrd.img
}
menuentry "Install AgentOS (arm64) — force reinstall" {
  linux /boot/agentos/vmlinuz console=ttyAMA0 quiet AGO_INSTALL=auto AGO_INSTALL_SRC=/dev/sr0 AGO_INSTALL_FORCE=1
  initrd /boot/agentos/initrd.img
}
menuentry "AgentOS arm64 (live, no install)" {
  linux /boot/agentos/vmlinuz console=ttyAMA0 quiet
  initrd /boot/agentos/initrd.img
}
EOF
# release.yml 沿用 x86 的 DEFAULT=3（x86 菜单第 4 项才是安装），arm64 只有 3 项；
# 越界值会让 GRUB 停在菜单/未定义项。夹到 0..2，默认 0=安装。
DEFAULT=${DEFAULT:-0}
case "$DEFAULT" in 0|1|2) ;; *) DEFAULT=0 ;; esac
sed -i "s/^set default=0/set default=$DEFAULT/" "$WORK/iso/EFI/BOOT/grub.cfg"
echo "  DEFAULT=$DEFAULT"
# p1 = arm64 ESP（13 生成，含 BOOTAA64.EFI + kernel/initrd）；p2 = squashfs 根
cp "$ESP" "$WORK/iso/boot/install/p1.img"
cp "$P2"  "$WORK/iso/boot/install/p2.img"

echo "[3/5] 把 EFI 镜像放进 ISO 根（El Torito 条目指向它）"
cp "$WORK/efi.img" "$WORK/iso/efi.img"

echo "[4/5] xorriso 造 UEFI ISO"
xorriso -as mkisofs -o "$OUT" \
  -V AGENTOS \
  -eltorito-alt-boot \
  -e efi.img \
  -no-emul-boot \
  -boot-load-size 1 \
  -isohybrid-gpt-basdat \
  "$WORK/iso" >/tmp/ago-arm64-iso.log 2>&1
tail -5 /tmp/ago-arm64-iso.log

echo "[5/5] 校验"
[ -f "$OUT" ] || { echo "!! ISO 没生成"; exit 1; }
xorriso -indev "$OUT" -report_el_torito as_mkisofs 2>/dev/null | grep -E 'efi|El Torito' | head -4 || true
ls -lh "$OUT" | awk '{print "  ISO", $5}'
echo "完成：$OUT"
