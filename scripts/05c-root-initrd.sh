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
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
AGO=$AGO_ROOT
TINY=${TINY:-/tmp/ago-initrd}
if command -v zstd >/dev/null; then INITRD_EXT=zst; else INITRD_EXT=gz; fi
OUT=${OUT:-$SRC/build/install/initramfs-root.cpio.$INITRD_EXT}
KREL=${KREL:-6.1.0-50-amd64}
KMOD=${KMOD:-$AGO_ROOT/rootfs-clean/lib/modules}
KMOD_WANT=${KMOD_WANT:-$SRC/scripts/kmod-want.txt}

AGENT_INIT=${AGENT_INIT:-$SRC/build/agent-init-static}
[ -x "$AGENT_INIT" ] || { echo "缺 $AGENT_INIT（先 make init）"; exit 1; }
# 架构守卫：交叉编译产物留在同一路径，混进 initrd 后内核 exec 直接 ENOEXEC 掉进 busybox shell
# （本轮实测：aarch64 init 塞进 x86 initrd → 启动停在 "/ #"）。这里按 file 的 machine 字段核对。
EXPECT_ARCH=${EXPECT_ARCH:-$(uname -m)}
case "$EXPECT_ARCH" in
  x86_64) PAT="x86-64";;
  aarch64|arm64) PAT="aarch64";;
  *) PAT="$EXPECT_ARCH";;
esac
file "$AGENT_INIT" | grep -q "$PAT" || {
  echo "init 架构不符：期望 $EXPECT_ARCH，实际 $(file -b "$AGENT_INIT" | cut -d, -f2)"
  echo "  重新编译：make init CC=gcc（x86_64）或 make init CC=aarch64-linux-gnu-gcc"
  exit 1; }

echo "[1/4] busybox（静态）"
BB=${BB:-$AGO_ROOT/busybox-static}
[ -x "$BB" ] && file "$BB" | grep -q statically || { echo "缺静态 busybox"; exit 1; }

echo "[2/4] 骨架 + PID1"
sudo rm -rf "$TINY"
sudo mkdir -p "$TINY"/{bin,dev,proc,sys,tmp,etc,newroot,root/.ssh,var/agent,opt/agentos/bin,opt/agentos/share/ssh}
sudo cp "$BB" "$TINY/bin/busybox"; sudo chmod 755 "$TINY/bin/busybox"
for a in sh ls cat mount umount mkdir ps dmesg sleep echo insmod lsmod reboot poweroff switch_root; do
  sudo ln -sf /bin/busybox "$TINY/bin/$a"
done
# /init 就是 agent-init 本尊：它负责挂 squashfs 根并 chroot exec 磁盘上的自己
sudo install -m 755 "$AGENT_INIT" "$TINY/init"
cmp -s "$AGENT_INIT" "$TINY/init" || { echo "init 与 build 产物不一致"; exit 1; }

echo "[2b/4] SSH/TUI（安装器与 live 也要能开机自启 SSH）"
# 安装器/live 不 switch_root 到 p2，直接跑 initramfs；早期只把 dropbear 放进 p2，
# 于是安装阶段日志只有 "sshd: 缺 /opt/agentos/bin/dropbear"，远端进不来。
# 这里把同一套 dropbear、TUI、curl（安装器从 URL 下载公钥要用）带进 initramfs，
# 并补齐 dropbear 取用户/家目录/校验 shell/密码所需的 /etc/passwd、/etc/group、/etc/shadow、/etc/shells。
PAYLOAD=${PAYLOAD:-$SRC/build/payload}
for f in dropbear agentos-tui curl sftp-server; do
  if [ -x "$PAYLOAD/bin/$f" ]; then
    sudo install -m 755 "$PAYLOAD/bin/$f" "$TINY/opt/agentos/bin/$f"
  else
    echo "  ! payload 缺 bin/$f（对应能力不可用）"
  fi
done
if [ -x "$PAYLOAD/bin/sftp-server" ]; then
  sudo mkdir -p "$TINY/usr/libexec"
  sudo install -m 755 "$PAYLOAD/bin/sftp-server" "$TINY/usr/libexec/sftp-server"
  case "${AGENTOS_ARCH:-$(uname -m)}" in
    aarch64|arm64) AGO_LIBDIR=/lib/aarch64-linux-gnu ;;
    *)             AGO_LIBDIR=/lib/x86_64-linux-gnu ;;
  esac
  for lib in libc.so.6 libcrypto.so.3; do
    if [ -f "$PAYLOAD/bin/$lib" ]; then
      sudo install -m 755 "$PAYLOAD/bin/$lib" "$TINY/opt/agentos/bin/$lib"
    fi
  done
  if [ -f "$PAYLOAD/bin/libc.so.6" ]; then
    sudo mkdir -p "$TINY$AGO_LIBDIR"
    sudo ln -sf /opt/agentos/bin/libc.so.6 "$TINY$AGO_LIBDIR/libc.so.6"
  fi
fi
if [ -f "$PAYLOAD/share/ssh/dropbear_ed25519_host_key" ]; then
  sudo install -m 600 "$PAYLOAD/share/ssh/dropbear_ed25519_host_key" "$TINY/opt/agentos/share/ssh/dropbear_ed25519_host_key"
else
  echo "!! payload 缺 dropbear 主机密钥，initramfs 的 SSH 无法启动" >&2
fi
# 安装器不再带固定 authorized_keys；公钥由安装流程写入目标盘 p1。
printf 'root:x:0:0:root:/root:/opt/agentos/bin/agentos-tui\nagent:x:1000:1000:Agent:/var/agent:/bin/sh\n' | sudo tee "$TINY/etc/passwd" >/dev/null
printf 'root:x:0:\nagent:x:1000:\n' | sudo tee "$TINY/etc/group" >/dev/null
printf '/bin/sh\n/opt/agentos/bin/agentos-tui\n' | sudo tee "$TINY/etc/shells" >/dev/null
ROOT_PW_HASH='$6$agentosagentos$Je1tWzwQYIATbPv4z3NgQVB78fdoY9gJ03hPRTDV4.tIAS9VR5Mh7AsISwe1efRDyGoZVkJFq/hNK5UezYved/'
printf 'root:%s:0:0:99999:7:::\nagent:!:0:0:99999:7:::\n' "$ROOT_PW_HASH" | sudo tee "$TINY/etc/shadow" >/dev/null
sudo chmod 600 "$TINY/etc/shadow"
if [ -f "$PAYLOAD/share/ca-certificates.crt" ]; then
  sudo mkdir -p "$TINY/etc/ssl/certs"
  sudo install -m 644 "$PAYLOAD/share/ca-certificates.crt" "$TINY/etc/ssl/certs/ca-certificates.crt"
fi
sudo chown 0:0 "$TINY/root"
sudo chmod 700 "$TINY/root" "$TINY/root/.ssh"
echo "  ssh: dropbear $(stat -c%s "$TINY/opt/agentos/bin/dropbear" 2>/dev/null || echo 0) B, " \
     "tui $(stat -c%s "$TINY/opt/agentos/bin/agentos-tui" 2>/dev/null || echo 0) B, " \
     "curl $(stat -c%s "$TINY/opt/agentos/bin/curl" 2>/dev/null || echo 0) B, " \
     "key $(stat -c%s "$TINY/opt/agentos/share/ssh/dropbear_ed25519_host_key" 2>/dev/null || echo 0) B"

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
# 必须复制**本次构建实际用的**清单：arm64 与 x86 的清单不同（virtio_scsi/ahci 等），
# 以前无论架构都抄 x86 的 kmod-want.txt，arm64 启动时就会漏 insmod，CD/SCSI 盘看不到。
sudo cp -L "$KMOD_WANT" "$TINY/kmod-want.txt" 2>/dev/null || sudo cp -L "$SRC/scripts/kmod-want.txt" "$TINY/kmod-want.txt" 2>/dev/null || true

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
FW=${FW:-$SRC/build/firmware}
if [ -d "$FW" ]; then
    n=$(find "$FW" -type f | wc -l)
    if [ "$n" -gt 0 ]; then
        sudo mkdir -p "$TINY/lib/firmware"
        sudo cp -a "$FW/." "$TINY/lib/firmware/"
        echo "  固件 $n 个 / $(du -sh "$TINY/lib/firmware" | cut -f1) 已入 initramfs"
    fi
else
    echo "  ! $FW 不存在（x86 先跑 scripts/05d-firmware.sh），GPU 真机 modeset 会失败"
fi
echo "  字体 $(sudo ls "$TINY/opt/agentos/share" | wc -l) 个已入 initramfs"
echo "  模块 $(sudo find "$TINY/lib/modules" -name '*.ko' | wc -l) 个"

echo "[4/4] 打包"
mkdir -p "$(dirname "$OUT")"
# 压缩用 zstd：本机内核 CONFIG_RD_ZSTD=y，实测同样内容 zstd -19 比 gzip -9 小、解压快一个量级
# （initrd 已涨到 43MB 量级，解压时间直接决定物理机开机到出对话框的时间）。
# 打包分两步，别用管道：管道里任何一段失败都会留下"看起来有文件、其实没压"的产物。
TMPCPIO=${TMPCPIO:-/tmp/ago-initrd-$$.cpio}
# 第六十一轮踩到的坑：容器里 root 居然不能把"属主是普通用户的文件"截断（open 报 EACCES），
# 于是 python 打包分支在 sudo 下必失败。路径做成可覆盖，且失败后按 sudo 权限清理。
rm -f "$TMPCPIO" 2>/dev/null || sudo rm -f "$TMPCPIO"
# 第八十八轮：容器里 fs.protected_regular=2，root 对"别的用户所有、已存在"的文件
# 用 O_CREAT 打开会直接 EACCES（cpio.py 报 PermissionError）。所以这个临时文件必须
# 由 root 自己创建（sudo touch），别再 `: >` 后再 chmod 666。
sudo touch "$TMPCPIO"; sudo chmod 666 "$TMPCPIO"
if command -v cpio >/dev/null; then
  ( cd "$TINY" && sudo find . -print0 | sudo cpio --null -o --format=newc 2>/dev/null ) > "$TMPCPIO"
else
  sudo python3 "$SRC/scripts/cpio.py" mk "$TINY" "$TMPCPIO" >/dev/null
fi
# 第八十八轮：cpio 由 sudo 写出，属主是 root，后面用户身份的 zstd/rm 都会被拒
# （容器里 fs.protected_regular=2 的表现）。建完立刻交还属主再往下走。
sudo chown "$(id -u):$(id -g)" "$TMPCPIO" 2>/dev/null || true
sudo chmod 644 "$TMPCPIO" 2>/dev/null || true
BYTES=$(stat -c%s "$TMPCPIO" 2>/dev/null || echo 0)
if [ "$BYTES" -lt 1048576 ]; then echo "!! cpio 只有 ${BYTES}B（find/cpio 失败）" >&2; rm -f "$TMPCPIO"; exit 2; fi
case "$OUT" in
  *.zst) /usr/bin/zstd -19 -T0 -q -f -o "$OUT" < "$TMPCPIO" || { echo "!! zstd 压缩失败" >&2; rm -f "$TMPCPIO"; exit 2; } ;;
  *.gz)  gzip -9 -c "$TMPCPIO" > "$OUT" || { echo "!! gzip 压缩失败" >&2; rm -f "$TMPCPIO"; exit 2; } ;;
  *)     cp "$TMPCPIO" "$OUT" ;;
esac
rm -f "$TMPCPIO" 2>/dev/null || sudo rm -f "$TMPCPIO"
chmod 644 "$OUT" 2>/dev/null || true
ls -lh "$OUT" | awk '{print "  initrd", $5, $9}'
# 第五十八轮：压缩管道失败过一次（zstd 不在 PATH 时 cpio|zstd 那段会退化成未压缩 cpio，
# 文件名却仍是 .zst → 内核按 zstd 解压直接 "unsupported format"，initrd 全废）。
# 这里按扩展名核对魔数，不对就当场报错退出，别让坏包一路传进 ISO。
magic=$(head -c 4 "$OUT" | od -An -tx1 | tr -d ' \n')
case "$OUT" in
  *.zst) [ "$magic" = "28b52ffd" ] || { echo "!! initrd 魔数 $magic 不是 zstd（压缩管道失败？）" >&2; exit 2; } ;;
  *.gz)  # gzip 头是 1f 8b 08 + FLG；gzip -c 带原文件名时 FLG=08，旧校验只认
         # 1f8b0800 会把合法包误判。魔数只看前 3 字节（ID1/ID2/CM），FLG 任意。
         [ "$(head -c 3 "$OUT" | od -An -tx1 | tr -d ' \n')" = "1f8b08" ] || { echo "!! initrd 魔数 $magic 不是 gzip" >&2; exit 2; } ;;
esac
echo "  initrd 魔数 ok（$magic）"
