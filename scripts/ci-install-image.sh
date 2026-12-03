#!/usr/bin/env bash
# ci-install-image.sh — 用 ISO 在 QEMU 里无人值守装出一块真盘，产出 raw.img 与 qcow2
#
# 为什么不直接发 ISO：物理机/云主机用户拿到的是"可开机磁盘"，ISO 只是安装介质。
# 这条路走的是和真机完全相同的代码路径：SeaBIOS 起 ISO → 安装器写 MBR/GRUB/p1/p2/p3 →
# 回读校验通过 → 再用 qemu-img 转成 qcow2（-c 压缩）。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
ISO=${ISO:-$SRC/build/agentos-install2.iso}
KERNEL=${KERNEL:-/home/user/agentos/rootfs/boot/vmlinuz-6.1.0-50-amd64}
INITRD=${INITRD:-$(ls $SRC/build/install/initramfs-root.cpio.zst 2>/dev/null || echo $SRC/build/install/initramfs-root.cpio.gz)}
OUTDIR=${OUTDIR:-$SRC/build/release}
SIZE=${SIZE:-8G}
RAW=${RAW:-/tmp/agentos-raw.img}          # 中间盘放 /tmp：项目目录在某些文件系统上 qemu 拿不到写锁
QCOW_TMP=${QCOW_TMP:-/tmp/agentos.qcow2}
QCOW=${QCOW:-$OUTDIR/agentos.qcow2}
RAW_ZST=${RAW_ZST:-$OUTDIR/agentos-raw.img.zst}

mkdir -p "$OUTDIR"
rm -f "$RAW" "$QCOW" "$QCOW_TMP" "$RAW_ZST"
truncate -s "$SIZE" "$RAW"

echo "== 无人值守装机（$SIZE 目标盘）"
rm -f /tmp/ci-inst.log
# RAW 可能放在 /home/user/...（FUSE/网络文件系统不保证 POSIX 写锁）；显式关闭 QEMU 镜像锁，
# 避免 CI 在安装阶段直接报 Failed to get "write" lock。RAW 是本脚本独占的临时盘，不存在并发写。
qemu-system-x86_64 -machine q35 -cpu max -m 2048 -smp 2 \
  -kernel "$KERNEL" -initrd "$INITRD" \
  -append "console=ttyS0,115200 quiet AGO_INSTALL=auto AGO_INSTALL_REBOOT=0 AGO_SKIP_PROBE=1" \
  -cdrom "$ISO" -drive file="$RAW",format=raw,if=virtio,file.locking=off \
  -serial file:/tmp/ci-inst.log -display none -monitor none -nographic \
  >/tmp/ci-inst.out 2>&1 &
QPID=$!
for i in $(seq 1 150); do
  if grep -q "install: 完成，用时" /tmp/ci-inst.log 2>/dev/null; then break; fi
  if ! kill -0 "$QPID" 2>/dev/null; then echo "!! qemu 退出（装机未完成）"; tail -20 /tmp/ci-inst.log; exit 1; fi
  sleep 2
done
kill -9 "$QPID" 2>/dev/null || true
wait "$QPID" 2>/dev/null || true
for i in $(seq 1 20); do kill -0 "$QPID" 2>/dev/null || break; sleep 0.5; done
grep -E "p3 数据分区|分区表 ok|完成，用时" /tmp/ci-inst.log || { echo "!! 装机日志里没有完成标志"; tail -20 /tmp/ci-inst.log; exit 1; }

# 至少要有引导扇区与分区表（防止"完成但盘是空的"这种静默失败）
head -c 512 "$RAW" | od -An -t x1 | tail -1 | grep -q "55 aa" || { echo "!! raw.img 没有 0x55AA 引导签名"; exit 1; }
echo "== 转 qcow2（压缩）"
# qcow2 内部用 zstd 压（比默认 zlib 略小），但注意：模型本身是量化过的不可压数据，
# 再套一层 xz 只多花时间、几乎不省字节，所以 qcow2 不再二次压缩
qemu-img convert -U -O qcow2 -c -o compression_type=zstd "$RAW" "$QCOW_TMP"
mv -f "$QCOW_TMP" "$QCOW"
qemu-img info "$QCOW" | head -4
# raw 资产压成 .zst 上传。为什么不是 xz：实测 600MB 实体数据用 xz -9e 要 4m26s、
# 产出 523.5MB；zstd -19/--long=27 只要 1m35s、产出 524MB —— 差 1MB 却差 30 倍时间，
# 而且这份数据本身（量化 GGUF + squashfs-gzip）已接近熵极限，任何算法都压不动多少
echo "== zstd -19 压缩 raw（$(nproc) 线程）"
zstd -19 --long=27 -T0 -q -f -o "$RAW_ZST" "$RAW"
ls -lh "$RAW_ZST" "$QCOW" | awk '{print "  ", $9, $5}'
