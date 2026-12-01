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

VER=$(cd "$SRC" && git describe --tags --always --dirty 2>/dev/null || echo unknown)
VER=${AGENTOS_VERSION:-$VER}
printf '%s %s %s\n' "$VER" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$(uname -m)" | sudo tee "$ROOT/opt/agentos/VERSION" >/dev/null
echo "  版本标记：$(cat "$ROOT/opt/agentos/VERSION")"

echo "[2/4] PID1 与 busybox"
sudo install -m 755 "$SRC/build/agent-init-static" "$ROOT/opt/agentos/bin/agent-init"
# /init 必须是普通文件，不能是符号链接：switch_root 前的 access("/newroot/init") 会把
# 绝对符号链接按"当前 initramfs 根"解析，指向 /opt/... 的链在这里永远是 ENOENT。
sudo install -m 755 "${AGENT_INIT:-$SRC/build/agent-init-static}" "$ROOT/init"
BB=${BB:-/home/user/agentos/busybox-static}
[ -x "$BB" ] && file "$BB" | grep -q statically || { echo "缺静态 busybox"; exit 1; }
sudo cp "$BB" "$ROOT/bin/busybox"; sudo chmod 755 "$ROOT/bin/busybox"
# busybox 里有的常用 applet 全建软链：AI 想"用命令干活"（cat 读文件、sed 改行、
# grep 找串、tar 解包、wget 拉东西）就不用记路径。没有的（ssh/ftp）跳过不报错，
# 需要时用 /gh 从 Release 装对应的静态二进制到 bin/。
for a in sh ls cat mount umount mkdir ps dmesg sleep echo reboot poweroff \
         sed awk grep egrep fgrep cut tr head tail wc sort uniq tee nl od \
         base64 md5sum sha256sum tar gzip gunzip zcat unzip xz zstd \
         cp mv rm ln touch chmod chown chgrp df du free uptime date \
         find xargs env printf seq yes hexdump strings diff cmp \
         wget nc ping hostname ifconfig ip udhcpc route netstat nslookup \
         ash expr test touch stat du passwd su clear; do
  sudo ln -sf /bin/busybox "$ROOT/bin/$a"
done

# curl 在 squashfs 里是 /opt/agentos/bin/curl（静态版），给 /bin 一个软链，命令行里少记路径
[ -x "$ROOT/opt/agentos/bin/curl" ] && sudo ln -sf /opt/agentos/bin/curl "$ROOT/bin/curl"

# /etc/resolv.conf 必须是"存在的普通文件"：DNS 走 bind-mount 覆盖它，只读 squashfs 里不能凭空创建
sudo touch "$ROOT/etc/resolv.conf"

# /etc/passwd、/etc/group：镜像里原来一个都没有，凡是调 getpwuid() 的程序全都会退化。
# 实测 `ssh -V` 在 guest 里先打 "Warning: failed to identify current user. Trying anyway."
# ——dbclient/sshd/scp 找家目录、找 ~/.ssh 都靠这张表，没有它就只能靠 -y 硬顶。
sudo mkdir -p "$ROOT/etc"
printf 'root:x:0:0:root:/var/agent:/bin/sh\nagent:x:1000:1000:Agent:/var/agent:/bin/sh\n' | sudo tee "$ROOT/etc/passwd" >/dev/null
printf 'root:x:0:\nagent:x:1000:\n' | sudo tee "$ROOT/etc/group" >/dev/null
printf 'agentos\n' | sudo tee "$ROOT/etc/hostname" >/dev/null
sudo mkdir -p "$ROOT/root" "$ROOT/var/agent"
sudo chmod 700 "$ROOT/root"
echo "  /etc/passwd: root(0) + agent(1000)，/etc/group 同名组"

# curl 的默认 CA 路径是 /etc/ssl/certs/ca-certificates.crt，不放这里它会一律证书校验失败
if [ -f "$PAYLOAD/share/ca-certificates.crt" ]; then
  sudo mkdir -p "$ROOT/etc/ssl/certs"
  sudo cp "$PAYLOAD/share/ca-certificates.crt" "$ROOT/etc/ssl/certs/ca-certificates.crt"
  echo "  CA 包 $(stat -c%s "$ROOT/etc/ssl/certs/ca-certificates.crt") 字节 → /etc/ssl/certs/ca-certificates.crt"
fi

echo "[3/4] glibc（llama-server 是动态链接，init 自己是静态的）"
if [ -n "${SYSROOT:-}" ]; then
  # 交叉编译的产物不能 ldd（本机 loader 不认识 aarch64），按 DT_NEEDED 从 sysroot 里取
  get_needed() { readelf -d "$1" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'; }
  sudo mkdir -p "$ROOT/lib"
  # 只拷 llama-server 自己的 NEEDED 不够：它的 impl .so 还要 libstdc++/libgcc_s/libm，
  # 漏一层就是 exec 直接 status=127（实测 arm64 首次启动就这么挂的）。
  # 用 BFS 把 NEEDED 闭包走完
  pending=$(for f in "$PAYLOAD"/bin/*; do get_needed "$f"; done | sort -u)
  done_list=" "
  while [ -n "$pending" ]; do
    next=""
    for n in $pending; do
      case "$done_list" in *" $n "*) continue ;; esac
      done_list="$done_list$n "
      hit=$(find "$SYSROOT/lib" "$SYSROOT/usr/lib" /usr/lib/gcc-cross/*/*/ -maxdepth 3 -name "$n" -print -quit 2>/dev/null || true)
      if [ -n "$hit" ]; then
        sudo cp -L "$hit" "$ROOT/lib/$n"
        for m in $(get_needed "$hit"); do
          case "$done_list" in *" $m "*) ;; *) next="$next $m";; esac
        done
      fi
    done
    pending="$next"
  done
  # 动态链接器：aarch64 的 ld-linux-aarch64.so.1 必须落在 /lib 下
  LDR=$(find "$SYSROOT/lib" -maxdepth 1 -name 'ld-linux-aarch64.so.1' -print -quit)
  [ -n "$LDR" ] && sudo cp -L "$LDR" "$ROOT/lib/ld-linux-aarch64.so.1"
else
for so in $(ldd "$PAYLOAD/bin/llama-server" 2>/dev/null | grep -oE '/[^ ()]+' | sort -u || true); do
  [ -e "$so" ] || continue
  sudo mkdir -p "$ROOT$(dirname "$so")"
  sudo cp -L "$so" "$ROOT$so"
done
fi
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
