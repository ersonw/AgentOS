#!/usr/bin/env bash
# 09-rootfs-squashfs.sh — 造磁盘上的"真根文件系统"分区镜像（p2，squashfs）
#
# p1（FAT32）只放引导资产（内核 + 精简 initrd + GRUB），系统本体在 p2：
#   /opt/agentos  引擎 llama-server、全部 CPU 后端变体、字体词表、agent-init
#   /models       GGUF 模型（开箱即用那一个）
#   /init         -> /opt/agentos/bin/agent-init（switch_root 之后磁盘上的 PID1）
#   /bin/busybox  AGO_SHELL 子 shell 用
# 内核 cmdline：root=/dev/vda2 rootfstype=squashfs rootwait
# 产出 build/install/p2.img（安装器按 LBA 偏移原样写盘，不需要分区头）
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO=/home/user/agentos
PAYLOAD=${PAYLOAD:-$SRC/build/payload}
MODEL=${MODEL:-$AGO/models/qwen2.5-0.5b-instruct-q4_k_m.gguf}
ROOT=${ROOT:-/tmp/ago-root}
OUT=${OUT:-$SRC/build/install/p2.img}

command -v mksquashfs >/dev/null || { echo "缺 mksquashfs（apt install squashfs-tools）"; exit 1; }
[ -x "$PAYLOAD/bin/llama-server" ] || { echo "缺 payload：先跑 scripts/06-payload.sh"; exit 1; }
[ -f "$MODEL" ] || { echo "缺模型 $MODEL"; exit 1; }

echo "[1/4] 搭根树"
sudo rm -rf "$ROOT"
sudo mkdir -p "$ROOT"/{bin,dev,proc,sys,tmp,etc,var/agent,opt/agentos/{bin,share,lib/backends},models}
sudo cp -a "$PAYLOAD/bin/." "$ROOT/opt/agentos/bin/"
sudo cp -a "$PAYLOAD/share/." "$ROOT/opt/agentos/share/"
sudo cp -a "$PAYLOAD/lib/." "$ROOT/opt/agentos/lib/" 2>/dev/null || true
# e2fsprogs（mke2fs/resize2fs）：数据分区首次格式化与云主机扩容都要用
[ -d "$PAYLOAD/sbin" ] && sudo cp -a "$PAYLOAD/sbin" "$ROOT/opt/agentos/" || echo "!! payload 里没有 sbin"

echo "[2/4] PID1 与 busybox"
sudo install -m 755 "$SRC/build/agent-init-static" "$ROOT/opt/agentos/bin/agent-init"
# /init 必须是普通文件，不能是符号链接：switch_root 前的 access("/newroot/init") 会把
# 绝对符号链接按"当前 initramfs 根"解析，指向 /opt/... 的链在这里永远是 ENOENT。
sudo install -m 755 "$SRC/build/agent-init-static" "$ROOT/init"
BB=/home/user/agentos/busybox-static
[ -x "$BB" ] && file "$BB" | grep -q statically || { echo "缺静态 busybox"; exit 1; }
sudo cp "$BB" "$ROOT/bin/busybox"; sudo chmod 755 "$ROOT/bin/busybox"
for a in sh ls cat mount umount mkdir ps dmesg sleep echo reboot poweroff; do
  sudo ln -sf /bin/busybox "$ROOT/bin/$a"
done

# /etc/resolv.conf 必须是"存在的普通文件"：DNS 走 bind-mount 覆盖它，只读 squashfs 里不能凭空创建
sudo touch "$ROOT/etc/resolv.conf"

# curl 的默认 CA 路径是 /etc/ssl/certs/ca-certificates.crt，不放这里它会一律证书校验失败
if [ -f "$PAYLOAD/share/ca-certificates.crt" ]; then
  sudo mkdir -p "$ROOT/etc/ssl/certs"
  sudo cp "$PAYLOAD/share/ca-certificates.crt" "$ROOT/etc/ssl/certs/ca-certificates.crt"
  echo "  CA 包 $(stat -c%s "$ROOT/etc/ssl/certs/ca-certificates.crt") 字节 → /etc/ssl/certs/ca-certificates.crt"
fi

echo "[3/4] glibc（llama-server 是动态链接，init 自己是静态的）"
for so in $(ldd "$PAYLOAD/bin/llama-server" 2>/dev/null | grep -oE '/[^ ()]+' | sort -u || true); do
  [ -e "$so" ] || continue
  sudo mkdir -p "$ROOT$(dirname "$so")"
  sudo cp -L "$so" "$ROOT$so"
done
sudo mkdir -p "$ROOT/lib64"
sudo cp -L /lib64/ld-linux-x86-64.so.2 "$ROOT/lib64/" 2>/dev/null || \
sudo cp -L /lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 "$ROOT/lib/" 2>/dev/null || true

echo "[4/4] 模型 + mksquashfs（$(du -h "$MODEL" | cut -f1)）"
sudo cp "$MODEL" "$ROOT/models/"
mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
mksquashfs "$ROOT" "$OUT" -noappend -comp gzip -b 131072 -no-progress >/dev/null
# 补齐到 1MB 整数倍：squashfs 只按 bytes_used 读数据，尾部填充无副作用；
# 而分区大小由镜像文件长度算出来，两边都对齐 1MB 才不会出现"镜像比分区大 4KB"→mount EINVAL（账本 E51）
SZ=$(stat -c%s "$OUT"); PAD=$(( (SZ + 1048576 - 1) / 1048576 * 1048576 ))
[ "$PAD" -gt "$SZ" ] && truncate -s "$PAD" "$OUT" && echo "  已补齐到 $((PAD/1048576)) MB（原 $SZ 字节）"
ls -lh "$OUT" | awk '{print "  p2.img", $5}'
# 自检：镜像头部魔数必须是 hsqs，否则内核 mount squashfs 直接 EINVAL
head -c 4 "$OUT" | od -An -c | grep -q h && echo "  squashfs 魔数 ok（$(head -c 4 "$OUT")）"
