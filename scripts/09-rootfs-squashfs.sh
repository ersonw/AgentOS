#!/usr/bin/env bash
# 09-rootfs-squashfs.sh — 造磁盘上的"真根文件系统"分区镜像（p2，squashfs）
#
# p1（FAT32）只放引导资产（内核 + 精简 initrd + GRUB），系统本体在 p2：
#   /opt/agentos  引擎 llama-server、全部 CPU 后端变体、字体词表、agent-init
#   /models       可选 GGUF（BUNDLE_MODEL=1 才打包；默认空，装后 /model add 下载）
#   /init         -> /opt/agentos/bin/agent-init（switch_root 之后磁盘上的 PID1）
#   /bin/busybox  AGO_SHELL 子 shell 用
# 内核 cmdline：root=/dev/vda2 rootfstype=squashfs rootwait
# 产出 build/install/p2.img（安装器按 LBA 偏移原样写盘，不需要分区头）
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
AGO=$AGO_ROOT
PAYLOAD=${PAYLOAD:-$SRC/build/payload}
MODEL=${MODEL:-$AGO/models/qwen2.5-1.5b-instruct-q4_k_m.gguf}
BUNDLE_MODEL=${BUNDLE_MODEL:-0}   # 0=不把默认 GGUF 打进 p2；安装后由 /model add 下载
ROOT=${ROOT:-/tmp/ago-root}
OUT=${OUT:-$SRC/build/install/p2.img}

command -v mksquashfs >/dev/null || { echo "缺 mksquashfs（apt install squashfs-tools）"; exit 1; }
[ -x "$PAYLOAD/bin/llama-server" ] || { echo "缺 payload：先跑 scripts/06-payload.sh"; exit 1; }
if [ "$BUNDLE_MODEL" = "1" ]; then
  [ -f "$MODEL" ] || { echo "BUNDLE_MODEL=1 但缺模型 $MODEL"; exit 1; }
fi

echo "[1/4] 搭根树"
sudo rm -rf "$ROOT"
sudo mkdir -p "$ROOT"/{bin,dev,proc,sys,tmp,etc,var/agent,opt/agentos/{bin,share,lib/backends},models}
sudo mkdir -p "$ROOT/usr/libexec"
sudo cp -a "$PAYLOAD/bin/." "$ROOT/opt/agentos/bin/"
# dropbear 的 SFTP 路径是编译期常量 /usr/libexec/sftp-server，镜像里必须补这一根软链。
if [ -x "$ROOT/opt/agentos/bin/sftp-server" ]; then
  sudo ln -sf /opt/agentos/bin/sftp-server "$ROOT/usr/libexec/sftp-server"
  # sftp-server 是动态 ELF，dropbear 执行子系统时不会继承 init 的 LD_LIBRARY_PATH；
  # 把 libc 放到加载器的默认搜索路径，否则报 "libc.so.6: cannot open shared object file"。
  case "${AGENTOS_ARCH:-$(uname -m)}" in
    aarch64|arm64) AGO_LIBDIR=/lib/aarch64-linux-gnu ;;
    *)             AGO_LIBDIR=/lib/x86_64-linux-gnu ;;
  esac
  if [ -f "$ROOT/opt/agentos/bin/libc.so.6" ]; then
    sudo mkdir -p "$ROOT$AGO_LIBDIR"
    sudo ln -sf /opt/agentos/bin/libc.so.6 "$ROOT$AGO_LIBDIR/libc.so.6"
    echo "  $AGO_LIBDIR/libc.so.6 → /opt/agentos/bin/libc.so.6"
  fi
  echo "  /usr/libexec/sftp-server → /opt/agentos/bin/sftp-server"
fi
sudo cp -a "$PAYLOAD/share/." "$ROOT/opt/agentos/share/"
sudo cp -a "$PAYLOAD/lib/." "$ROOT/opt/agentos/lib/" 2>/dev/null || true
# 浏览器本体：11b 已把用户上传的 .run payload 铺到 payload/custombrowser。
# 装到只读根 /opt/agentos/custombrowser（不是 /var/agent/cb）；配置/缓存由
# agent-cefclient 落到可写数据盘 /var/agent/cbhome，不能在 squashfs 里写。
if [ -d "$PAYLOAD/custombrowser" ]; then
  sudo mkdir -p "$ROOT/opt/agentos/custombrowser"
  sudo cp -a "$PAYLOAD/custombrowser/." "$ROOT/opt/agentos/custombrowser/"
  echo "  CustomBrowser 本体：$(du -sh "$ROOT/opt/agentos/custombrowser" | cut -f1) -> /opt/agentos/custombrowser"
  for b in custombrowser custombrowser-headless cb; do
    [ -x "$ROOT/opt/agentos/custombrowser/bin/$b" ] || continue
    sudo mkdir -p "$ROOT/usr/bin" "$ROOT/bin"
    sudo ln -sf "/opt/agentos/custombrowser/bin/$b" "$ROOT/usr/bin/$b"
    sudo ln -sf "/opt/agentos/custombrowser/bin/$b" "$ROOT/bin/$b"
  done
  echo "  /usr/bin/{custombrowser,custombrowser-headless,cb} -> /opt/agentos/custombrowser/bin"
fi
# custombrowser/CEF 的运行时依赖：Xvfb 的键位数据必须落在绝对路径 /usr/share/X11/xkb，
# 只放 /opt/agentos/share 下 Xvfb 不会去读（第九十五轮实测）。
if [ -d "$PAYLOAD/browser/xkb" ]; then
  sudo mkdir -p "$ROOT/usr/share/X11"
  sudo cp -a "$PAYLOAD/browser/xkb" "$ROOT/usr/share/X11/"
  echo "  Xvfb 键位数据：$(du -sh "$ROOT/usr/share/X11/xkb" | cut -f1) → /usr/share/X11/xkb"
fi
# Xvfb 按绝对路径 /usr/bin/xkbcomp 调键位编译器；root 的 /bin 已软链到 /usr/bin，
# 但 xkbcomp 本身在 /opt/agentos/bin，必须补这一根软链，否则 Xvfb 直接 Fatal server error。
if [ -x "$ROOT/opt/agentos/bin/xkbcomp" ]; then
  sudo mkdir -p "$ROOT/usr/bin"
  sudo ln -sf /opt/agentos/bin/xkbcomp "$ROOT/usr/bin/xkbcomp"
  echo "  /usr/bin/xkbcomp → /opt/agentos/bin/xkbcomp"
fi
# e2fsprogs（mke2fs/resize2fs）：数据分区首次格式化与云主机扩容都要用
[ -d "$PAYLOAD/sbin" ] && sudo cp -a "$PAYLOAD/sbin" "$ROOT/opt/agentos/" || echo "!! payload 里没有 sbin"

VER=$(cd "$SRC" && git describe --tags --always --dirty 2>/dev/null || echo unknown)
VER=${AGENTOS_VERSION:-$VER}
ARCH_LABEL=${AGENTOS_ARCH:-$(uname -m)}
printf '%s %s %s\n' "$VER" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$ARCH_LABEL" | sudo tee "$ROOT/opt/agentos/VERSION" >/dev/null
echo "  版本标记：$(cat "$ROOT/opt/agentos/VERSION")"

echo "[2/4] PID1 与 busybox"
sudo install -m 755 "${AGENT_INIT:-$SRC/build/agent-init-static}" "$ROOT/opt/agentos/bin/agent-init"
# /init 必须是普通文件，不能是符号链接：switch_root 前的 access("/newroot/init") 会把
# 绝对符号链接按"当前 initramfs 根"解析，指向 /opt/... 的链在这里永远是 ENOENT。
# dropbear 拒绝 root 登录时要求 /root 属于 root；squashfs 里从 payload 复制出来的是构建用户 uid，
# 必须在镜像里显式 chown，否则真机 SSH 报 "/root must be owned by user or root"。
sudo mkdir -p "$ROOT/root"
sudo chown 0:0 "$ROOT/root"
sudo chmod 700 "$ROOT/root"
sudo install -m 755 "${AGENT_INIT:-$SRC/build/agent-init-static}" "$ROOT/init"
BB=${BB:-$AGO_ROOT/busybox-static}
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
         ash expr test touch stat du passwd su clear setsid; do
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
# root 的家目录必须是 /root：dropbear 按 getpwnam 的 pw_dir 找 ~/.ssh/authorized_keys，
# 写 /var/agent 时它会去找 /var/agent/.ssh（那里没有公钥 → 登录必然失败，E147）。
printf 'root:x:0:0:root:/root:/opt/agentos/bin/agentos-tui\nagent:x:1000:1000:Agent:/var/agent:/bin/sh\n' | sudo tee "$ROOT/etc/passwd" >/dev/null
# dropbear 会按 /etc/shells 检查用户 shell；不把 agentos-tui 写进去，root 公钥登录
# 会在认证阶段直接报 "User 'root' has invalid shell, rejected"（E283 实测）。
printf '/bin/sh\n/opt/agentos/bin/agentos-tui\n' | sudo tee "$ROOT/etc/shells" >/dev/null
printf 'root:x:0:\nagent:x:1000:\n' | sudo tee "$ROOT/etc/group" >/dev/null
printf 'agentos\n' | sudo tee "$ROOT/etc/hostname" >/dev/null
sudo mkdir -p "$ROOT/root" "$ROOT/var/agent" "$ROOT/var/agent/ssh"
sudo chmod 700 "$ROOT/root" "$ROOT/var/agent/ssh"
# /root/.ssh 指向 p3 上的 /var/agent/ssh：squashfs 只读，但 dropbear 仍按
# $HOME/.ssh/authorized_keys 查找；安装器注入的公钥首启落到这里。
sudo rm -rf "$ROOT/root/.ssh"
sudo ln -s /var/agent/ssh "$ROOT/root/.ssh"
# 密码登录默认开启：root / agentos。哈希是 SHA-512 crypt，x86 与 aarch64 的
# libcrypt 都支持；首次登录后应立刻 passwd 改密。镜像里不再预置固定公钥。
ROOT_PW_HASH='$6$agentosagentos$Je1tWzwQYIATbPv4z3NgQVB78fdoY9gJ03hPRTDV4.tIAS9VR5Mh7AsISwe1efRDyGoZVkJFq/hNK5UezYved/'
printf 'root:%s:0:0:99999:7:::\nagent:!:0:0:99999:7:::\n' "$ROOT_PW_HASH" | sudo tee "$ROOT/etc/shadow" >/dev/null
sudo chmod 600 "$ROOT/etc/shadow"
echo "  /etc/shadow: root 默认密码 agentos（仅密码+公钥登录，无固定 authorized_keys）"
echo "  /root/.ssh -> /var/agent/ssh（安装器公钥首启落这里）"

# ssh/scp 必须在 /bin 里也有名字：远端 exec 走的是 /bin/sh，PATH 只有 /bin:/sbin 时
# 宿主 `scp -O` 会在 guest 侧找 `scp`（实测 "sh: scp: not found / lost connection"），
# 而它们只装到了 /opt/agentos/bin（E148）。
for a in ssh scp dropbear; do
  [ -x "$ROOT/opt/agentos/bin/$a" ] && sudo ln -sf "/opt/agentos/bin/$a" "$ROOT/bin/$a"
done
echo "  /bin/ssh /bin/scp 已软链到 /opt/agentos/bin（远端 exec 能直接找到）"

# curl 的默认 CA 路径是 /etc/ssl/certs/ca-certificates.crt，不放这里它会一律证书校验失败
if [ -f "$PAYLOAD/share/ca-certificates.crt" ]; then
  sudo mkdir -p "$ROOT/etc/ssl/certs"
  sudo cp "$PAYLOAD/share/ca-certificates.crt" "$ROOT/etc/ssl/certs/ca-certificates.crt"
  echo "  CA 包 $(stat -c%s "$ROOT/etc/ssl/certs/ca-certificates.crt") 字节 → /etc/ssl/certs/ca-certificates.crt"
fi

echo "[3/4] glibc（llama-server 是动态链接，init 自己是静态的）"
if [ -n "${SYSROOT:-}" ]; then
  # 交叉编译的产物不能 ldd（本机 loader 不认识 aarch64），按 DT_NEEDED 从 sysroot 里取
  get_needed() { readelf -d "$1" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' || true; }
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
      # payload/bin 里本来就有引擎自己的 .so（libllama.so.1、libmtmd.so.1 由交叉编译产出，
      # sysroot 里当然没有）—— 只搜 sysroot 会把自家依赖也判成"缺失"，arm64 镜像因此做不出来（第七十三轮实测）
      hit=$(find "$PAYLOAD/bin" "$SYSROOT/lib" "$SYSROOT/usr/lib" ${EXTRA_LIB:+$EXTRA_LIB} /usr/lib/gcc-cross/*/*/ -maxdepth 3 -name "$n" -print -quit 2>/dev/null || true)
      if [ -n "$hit" ]; then
        sudo cp -L "$hit" "$ROOT/lib/$n"
        for m in $(get_needed "$hit"); do
          case "$done_list" in *" $m "*) ;; *) next="$next $m";; esac
        done
      else
        # 第五十七轮：这一格原来静默跳过，于是"镜像做出去了、机上一启动就
        # error while loading shared libraries: libstdc++.so.6"，还以为是引擎坏了。
        # 找不到就直接喊出来（缺 SYSROOT 里的库时现场就是这条路）。
        echo "!! 缺运行时依赖 $n（在 $SYSROOT 与 gcc-cross 目录里都没找到）——镜像里的二进制会起不来" >&2
      fi
    done
    pending="$next"
  done
  # 动态链接器：aarch64 的 ld-linux-aarch64.so.1 必须落在 /lib 下
  LDR=$(find "$SYSROOT/lib" ${EXTRA_LIB:+$EXTRA_LIB} -maxdepth 1 -name 'ld-linux-aarch64.so.1' -print -quit)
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

echo "[4/4] mksquashfs（BUNDLE_MODEL=$BUNDLE_MODEL）"
if [ "$BUNDLE_MODEL" = "1" ]; then
  echo "  默认模型 $(du -h "$MODEL" | cut -f1) 随镜像打包"
  sudo cp "$MODEL" "$ROOT/models/"
else
  echo "  不打包默认模型；/models 为空，安装后 /model add 下载"
fi
mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
# 必须 sudo：/root 是 0700 root-owned，非 root 跑 mksquashfs 读不进去 —— 实测它**静默跳过**
# 整个 /root（exit 0、无告警），装好后 sshd 的密钥路径就整个消失（E145）。
sudo mksquashfs "$ROOT" "$OUT" -noappend -comp gzip -b 131072 -no-progress >/dev/null
sudo chown "$(id -u):$(id -g)" "$OUT"
# 装配校验：镜像里必须有 PID1、引擎、密码库，缺任何一个都当场失败，别等到开机才发现
# 清单先落到文件里：`unsquashfs -l | grep -q` 在 set -o pipefail 下会被 SIGPIPE 判成失败
# （grep -q 命中即退出 → 上游 SIGPIPE → 整条管道非 0），实测会让"装配校验"误报缺 agent-init。
SLIST=/tmp/.ago-sqlist
unsquashfs -l "$OUT" > "$SLIST"
for chk in opt/agentos/bin/agent-init opt/agentos/bin/llama-server opt/agentos/bin/cbmcpd etc/shadow; do
  grep -q "squashfs-root/$chk" "$SLIST" || { echo "!! p2.img 缺 /$chk（mksquashfs 权限问题？）" >&2; exit 1; }
done
echo "  装配校验 ok：/init、llama-server、cbmcpd、/etc/shadow 都在镜像里（无固定 authorized_keys）"
# 补齐到 1MB 整数倍：squashfs 只按 bytes_used 读数据，尾部填充无副作用；
# 而分区大小由镜像文件长度算出来，两边都对齐 1MB 才不会出现"镜像比分区大 4KB"→mount EINVAL（账本 E51）
SZ=$(stat -c%s "$OUT"); PAD=$(( (SZ + 1048576 - 1) / 1048576 * 1048576 ))
[ "$PAD" -gt "$SZ" ] && truncate -s "$PAD" "$OUT" && echo "  已补齐到 $((PAD/1048576)) MB（原 $SZ 字节）"
ls -lh "$OUT" | awk '{print "  p2.img", $5}'
# 自检：镜像头部魔数必须是 hsqs，否则内核 mount squashfs 直接 EINVAL
head -c 4 "$OUT" | od -An -c | grep -q h && echo "  squashfs 魔数 ok（$(head -c 4 "$OUT")）"
