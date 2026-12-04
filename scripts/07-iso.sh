#!/usr/bin/env bash
# 07-iso.sh — 打「一张盘能开机」的混合启动 ISO（BIOS + UEFI 双启动）
#
# 为什么先做 ISO 而不是安装器：真机装机的第一步永远是"从介质启动"。
# 之前只有 -kernel/-initrd 直启，物理机上根本没有这条路；
# 用 grub-mkrescue 生成的 hybrid 镜像才能塞进 U 盘、放进光驱，
# 也能直接被 QEMU 的 SeaBIOS 和 OVMF 分别加载——这是"能在所有物理机上跑"的前置条件。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
ARCH=${ARCH:-x86_64}
case "$ARCH" in
  x86_64)  KREL_DEF=6.1.0-50-amd64 ;;
  aarch64) KREL_DEF=6.1.0-50-arm64 ;;
  *) echo "不支持的 ARCH=$ARCH"; exit 1;;
esac
KERNEL=${KERNEL:-$AGO_ROOT/rootfs/boot/vmlinuz-$KREL_DEF}
# 默认必须用 05c 刚构建的"磁盘形态"initrd：老 agentos-tiny.cpio.gz 是 553MB 时代
# 的单体 initramfs，里面的 PID1 是旧 installment 逻辑（只写 p1、不写 p2），
# 拿它做安装介质会"装完 65MB 就报成功"，磁盘根本开不了机（本轮实测踩到）。
INITRD=${INITRD:-$(ls $SRC/build/install/initramfs-root.cpio.zst 2>/dev/null || echo $SRC/build/install/initramfs-root.cpio.gz)}
OUT=${OUT:-$SRC/build/agentos-live.iso}
# arm64 不能走 GRUB 的 grub-mkrescue 双启动路径：它没有 legacy BIOS，也不需要
# x86 的 boot.img/core.img。交给已经验证过 UEFI El Torito 布局的 16-arm64-iso.sh，
# 否则 07 会先在 08 的 efi_uga.mod 上断，再在 boot.img 检查上断。
if [ "$ARCH" = aarch64 ]; then
  ASSETS=${ASSETS:-$SRC/build/install}
  [ -f "$KERNEL" ] || { echo "缺内核 $KERNEL"; exit 1; }
  [ -f "$INITRD" ] || { echo "缺 initramfs $INITRD"; exit 1; }
  echo "[arm64] 重打 p1 ESP + UEFI ISO（08 -> 16）"
  ARCH=aarch64 KERNEL="$KERNEL" INITRD="$INITRD" OUTDIR="$ASSETS" \
    bash "$SRC/scripts/08-install-assets.sh"
  [ -f "$ASSETS/p2.img" ] || { echo "缺 $ASSETS/p2.img（先跑 09-rootfs-squashfs.sh）"; exit 1; }
  # 注意不能写成 `exec bash 16.sh K=...`：脚本名后面的 K=... 是位置参数，
  # 不是环境变量，16 会退回 build/install-arm64/esp.img（旧 64MB ESP），把刚造的
  # 69MB p1 丢掉。必须用 env 明确传进去，否则又会打出一张“用旧引导件”的 ISO。
  exec env K="$KERNEL" P2="$ASSETS/p2.img" ESP="$ASSETS/p1.img" \
    BOOTEFI="$ASSETS/BOOTAA64.EFI" INITRD="$INITRD" OUT="$OUT" OUTDIR="$ASSETS" \
    DEFAULT="${DEFAULT:-0}" bash "$SRC/scripts/16-arm64-iso.sh"
fi
WORK=/tmp/ago-iso
GFXPAYLOAD=${GFXPAYLOAD:-1024x768x24}
# GRUB 的 gfxpayload 决定内核拿到的 bpp：24=32bpp 常见，16=x16（老 VGA 机器）。
# 做成可注入，才能真的测 16bpp 下的 UI 覆盖而不是只测 32bpp。

[ -f "$KERNEL" ] || { echo "缺内核 $KERNEL"; exit 1; }
[ -f "$INITRD" ] || { echo "缺 initramfs $INITRD"; exit 1; }
command -v grub-mkrescue >/dev/null || { echo "缺 grub-mkrescue（apt install grub-pc-bin grub-efi-amd64-bin xorriso mtools）"; exit 1; }

echo "[1/4] 准备 iso 树"
rm -rf "$WORK"; mkdir -p "$WORK/iso/boot/agentos" "$WORK/iso/boot/grub"
cp "$KERNEL" "$WORK/iso/boot/agentos/vmlinuz"
cp "$INITRD" "$WORK/iso/boot/agentos/initramfs.cpio.gz"

# 安装资产（08 造）：p1.img / boot.img / core.img。放在介质上让 guest 挂 isofs 读，
# 不塞进 initramfs，避免 700MB 分区镜像被装两遍。装机时 init 会把它们原样写到目标盘。
ASSETS=${ASSETS:-$SRC/build/install}
HAVE_ASSETS=0
if [ -f "$ASSETS/p1.img" ]; then
  HAVE_ASSETS=1
  # 第九十一轮：p1 必须内嵌**本次**构建的 kernel/initrd。07 原来只拷贝现成的 p1，
  # 只要 08 没跟着重跑，ISO 和装出来的磁盘就会带着几小时前（甚至上一版）的 boot 阶段
  # initrd：实测 14:16 打的对照 ISO，p1 里 initrd 还是 00:13 的 27,320,038 B
  # （sha256 06b227a3…），而本次 05c 产的是 22,956,895 B（sha256 50c9e346…），
  # 装到盘上后 p1 与源 initrd 仍逐字节不同——早期 init（模块加载/找根/datapart）的
  # 修复就这么静默丢了。现在打 ISO 前用同一套 KERNEL/INITRD 重造 p1。
  echo "[0/4] 重打 p1.img：内嵌本次 kernel/initrd（避免装出来的盘带旧 boot 阶段）"
  ARCH=$ARCH KERNEL=$KERNEL INITRD=$INITRD OUTDIR=$ASSETS bash "$SRC/scripts/08-install-assets.sh"
  mkdir -p "$WORK/iso/boot/install"
  # p1 = FAT32 启动分区（内核+initrd+GRUB），p2 = squashfs 根（引擎+模型+init）
  for a in p1.img p2.img boot.img core.img; do
    [ -f "$ASSETS/$a" ] || { echo "  ! 缺 $ASSETS/$a（先跑 08 / 09）"; exit 1; }
    cp "$ASSETS/$a" "$WORK/iso/boot/install/"
  done
  echo "  安装资产已入介质：p1 $(du -h "$ASSETS/p1.img" | cut -f1) + p2 $(du -h "$ASSETS/p2.img" | cut -f1)"
else
  # 之前这里只打印一行警告就继续，仍生成一张带 "Install AgentOS" 菜单、却没有
  # /boot/install/*.img 的 ISO。QEMU 实测：选安装项后 init 挂上 /dev/sr0，
  # 报 "没有安装资产" / "没找到带安装资产的介质"，然后把用户丢回 live，rc 仍然是 0。
  # 发布链一旦漏跑 08，这种“成功”的安装盘会被直接上传。默认必须 fail fast；
  # 只有明确要纯 live 取证时才允许 ALLOW_LIVE_ONLY=1，并强制去掉安装菜单。
  if [ "${ALLOW_LIVE_ONLY:-0}" != "1" ]; then
    echo "!! 缺 $ASSETS/p1.img：拒绝生成带安装菜单却没有安装资产的 ISO" >&2
    echo "   先跑 scripts/08-install-assets.sh + scripts/09-rootfs-squashfs.sh；" >&2
    echo "   纯 live ISO 请显式 ALLOW_LIVE_ONLY=1（菜单不含安装项）" >&2
    exit 1
  fi
  echo "  ! 缺 $ASSETS/p1.img，按 ALLOW_LIVE_ONLY=1 生成纯 live ISO（菜单不含安装项）"
  DEFAULT=0
fi

# 两台机器内核命令行可以不一样，所以做成菜单：
#   默认项 = 串口 + fb 控制台（物理机接显示器/串口都能看）
#   安全项 = 强制 base 后端（老 CPU 或 GPU 后端崩了时的救命入口）
cat > "$WORK/iso/boot/grub/grub.cfg" <<'EOF'
set timeout=5
set default=0
# 无显示器的机器/服务器靠串口看菜单；有显卡的机器仍然吃 console 输出
serial --unit=0 --speed=115200
terminal_input console serial
terminal_output console serial
# E297：不要用 search --file。ISO 里没有独立文件系统驱动时 GRUB 会去试探
# 网络设备，实测报 "error: no server is specified"，随后 linux 命令变成
# "you need to load the kernel first"，整个安装盘不可启动。
# 这份配置只给 grub-mkrescue 用（安装盘 p1 的配置由 08 单独生成），直接锁定光驱根。
insmod iso9660
set root=(cd)

# 注意：菜单文字一律用 ASCII。grub-mkrescue 默认不带 CJK 字库（unicode.pf2 里没有
# 中文字形），中文菜单在真机上会显示成 "??????"——本轮在 BIOS 启动里实际见到过。
#
# gfxpayload 用 GRUB 自己的写法，取代已废弃的 vga=0x318（GRUB 会在屏幕上提示
# "vga=0x318 is deprecated"），仍然保证内核拿到 1024x768 真 framebuffer。

menuentry "AgentOS (standard boot)" {
    set gfxpayload=__GFXPAYLOAD__
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "AgentOS (safe: force CPU baseline backend)" {
    set gfxpayload=__GFXPAYLOAD__
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet GGML_BACKEND_PATH=/opt/agentos/lib/backends/base
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "AgentOS (debug: serial shell + verbose engine)" {
    set gfxpayload=__GFXPAYLOAD__
    linux /boot/agentos/vmlinuz console=ttyS0,115200 AGO_SHELL=1 AGO_ENGINE_LOG=console AGO_ENGINE_WAIT=1800000
    initrd /boot/agentos/initramfs.cpio.gz
}
EOF

# install 菜单只在资产真的存在时写入；纯 live 模式不能留下“点了装、其实没资产”的
# 死菜单。资产存在时 3 仍是安装项，保持 DEFAULT=3 的无人值守安装语义。
if [ "$HAVE_ASSETS" = 1 ]; then
cat >> "$WORK/iso/boot/grub/grub.cfg" <<'EOF'
menuentry "Install AgentOS to disk (wipes first hard disk)" {
    set gfxpayload=__GFXPAYLOAD__
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet AGO_INSTALL=auto AGO_INSTALL_SRC=/dev/sr0
    initrd /boot/agentos/initramfs.cpio.gz
}
EOF
fi

cat >> "$WORK/iso/boot/grub/grub.cfg" <<'EOF'
menuentry "AgentOS (live, German keyboard)" {
    set gfxpayload=__GFXPAYLOAD__
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet AGO_KBD_LAYOUT=de
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "AgentOS (live, French keyboard)" {
    set gfxpayload=__GFXPAYLOAD__
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet AGO_KBD_LAYOUT=fr
    initrd /boot/agentos/initramfs.cpio.gz
}
EOF

if [ "$HAVE_ASSETS" = 1 ]; then
cat >> "$WORK/iso/boot/grub/grub.cfg" <<'EOF'
menuentry "Install AgentOS to disk (German keyboard, wipes first hard disk)" {
    set gfxpayload=__GFXPAYLOAD__
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet AGO_INSTALL=auto AGO_INSTALL_SRC=/dev/sr0 AGO_KBD_LAYOUT=de
    initrd /boot/agentos/initramfs.cpio.gz
}
menuentry "Install AgentOS to disk (French keyboard, wipes first hard disk)" {
    set gfxpayload=__GFXPAYLOAD__
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet AGO_INSTALL=auto AGO_INSTALL_SRC=/dev/sr0 AGO_KBD_LAYOUT=fr
    initrd /boot/agentos/initramfs.cpio.gz
}
EOF
fi

cat >> "$WORK/iso/boot/grub/grub.cfg" <<'EOF'
menuentry "AgentOS (demo: auto-type nihao and ask)" {
    set gfxpayload=__GFXPAYLOAD__
    linux /boot/agentos/vmlinuz console=ttyS0,115200 quiet AGO_SKIP_PROBE=1 AGO_VKBD=nihao,spc,enter AGO_ENGINE_WAIT=1800000
    initrd /boot/agentos/initramfs.cpio.gz
}
EOF

# DEFAULT=<n> 指定默认菜单项：3 = 装到磁盘（做无人值守安装盘时就靠它，
# 也避免了"5 秒倒计时内键鼠注入"这类无法脚本化的验证）
DEFAULT=${DEFAULT:-0}
sed -i "s/^set default=.*/set default=$DEFAULT/" "$WORK/iso/boot/grub/grub.cfg"
sed -i "s/__GFXPAYLOAD__/$GFXPAYLOAD/g" "$WORK/iso/boot/grub/grub.cfg"
# 调试/取证时附加内核参数（例如 AGO_FBTEST=1、AGO_CMD=/version），不影响正常菜单
if [ -n "${GRUB_EXTRA:-}" ]; then
  sed -i "s|^\( *linux /boot/agentos/vmlinuz.*\)$|\1 $GRUB_EXTRA|" "$WORK/iso/boot/grub/grub.cfg"
  echo "  GRUB_EXTRA=$GRUB_EXTRA"
fi
echo "  gfxpayload=$GFXPAYLOAD"
echo "  默认菜单项 = $DEFAULT"

echo "[2/4] grub-mkrescue（BIOS eltorito + x86_64-efi 同时打进去）"
grub-mkrescue -o "$OUT" "$WORK/iso" 2>&1 | tail -3

echo "[3/4] 校验双启动结构"
xorriso -indev "$OUT" -report_el_torito as_mkisofs 2>/dev/null | grep -E "bios|efi" | head -4 || true
ls -lh "$OUT" | awk '{print "  ISO", $5}'

echo "[4/4] 完成：$OUT"
