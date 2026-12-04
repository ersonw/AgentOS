#!/usr/bin/env bash
# ci-install-image.sh — 用 ISO 在 QEMU 里无人值守装出一块真盘，产出 img.gz 与 qcow2
#
# 为什么不直接发 ISO：物理机/云主机用户拿到的是"可开机磁盘"，ISO 只是安装介质。
# 这条路走的是和真机完全相同的代码路径：SeaBIOS 起 ISO → 安装器写 MBR/GRUB/p1/p2/p3 →
# 回读校验通过 → 再用 gzip 压成 README/发布清单承诺的 .img.gz，并用 qemu-img 转 qcow2。
set -euo pipefail
SRC=$(cd "$(dirname "$0")/.." && pwd)
AGO_ROOT=${AGO_ROOT:-/home/user/agentos}
ISO=${ISO:-$SRC/build/agentos-install2.iso}
KERNEL=${KERNEL:-$AGO_ROOT/rootfs/boot/vmlinuz-6.1.0-50-amd64}
INITRD=${INITRD:-$(ls $SRC/build/install/initramfs-root.cpio.zst 2>/dev/null || echo $SRC/build/install/initramfs-root.cpio.gz)}
OUTDIR=${OUTDIR:-$SRC/build/release}
SIZE=${SIZE:-8G}
RAW=${RAW:-/tmp/agentos-raw.img}          # 中间盘放 /tmp：项目目录在某些文件系统上 qemu 拿不到写锁
QCOW_TMP=${QCOW_TMP:-/tmp/agentos.qcow2}
QCOW=${QCOW:-$OUTDIR/agentos.qcow2}
RAW_GZ=${RAW_GZ:-$OUTDIR/agentos-raw.img.gz}

for b in qemu-system-x86_64 qemu-img gzip python3; do
  command -v "$b" >/dev/null || { echo "缺 $b"; exit 1; }
done

mkdir -p "$OUTDIR"
rm -f "$RAW" "$QCOW" "$QCOW_TMP" "$RAW_GZ"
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

# E320 实测：QEMU 在 installer 打印“完成”后立刻被 kill，p3 标记扇区偶尔没有落进
# 宿主 RAW（guest 已 fsync，但 QEMU writeback 到 FUSE 宿主的时序不保证）。没有标记
# 时首次启动 datapart_setup 会判定“不是我们建的分区”，拒绝格式化 p3，结果
# /var/agent 只读、cb 数据目录不可写。这里按 MBR 的 p3 起点在宿主侧重写标记，
# 保证首次启动一定能格式化；这是构建介质的一部分，不改安装器的分区几何。
python3 - "$RAW" <<'PY'
import os, struct, sys
raw = sys.argv[1]
with open(raw, "r+b") as f:
    f.seek(446)
    entries = f.read(64)
    # 第 3 个分区项（offset 32）就是 p3；只要起点非 0 才写
    start = struct.unpack_from("<I", entries, 32 + 8)[0]
    if start:
        f.seek(start * 512)
        sec = bytearray(512)
        sec[0:15] = b"AGENTOS-DATA-P3"
        sec[16:33] = b"AGENTOS-INSTALLED"
        sec[40:43] = b"us\0"
        f.write(sec)
        f.flush()
        os.fsync(f.fileno())
        f.seek(start * 512)
        chk = f.read(512)
        if chk[0:15] != b"AGENTOS-DATA-P3" or chk[16:33] != b"AGENTOS-INSTALLED":
            raise SystemExit("!! p3 标记扇区回读失败")
        print(f"  p3 标记扇区已由宿主补写：LBA {start}")
PY

# 至少要有引导扇区与分区表（防止"完成但盘是空的"这种静默失败）
head -c 512 "$RAW" | od -An -t x1 | tail -1 | grep -q "55 aa" || { echo "!! raw.img 没有 0x55AA 引导签名"; exit 1; }
echo "== 转 qcow2（压缩）"
# qcow2 内部用 zstd 压（比默认 zlib 略小），但注意：模型本身是量化过的不可压数据，
# 再套一层 xz 只多花时间、几乎不省字节，所以 qcow2 不再二次压缩
qemu-img convert -U -O qcow2 -c -o compression_type=zstd "$RAW" "$QCOW_TMP"
mv -f "$QCOW_TMP" "$QCOW"
qemu-img info "$QCOW" | head -4
# README 与历史 Release 的发布资产是 .img.gz（用户执行 `gzip -dc ... | dd`），
# 不能在 CI 里改成 .raw.img.zst：命名和压缩格式一变，文档里的安装命令全部失效。
# 这里直接产出 gzip 包并做完整性校验；qcow2 已由 qemu-img 单独压缩。
echo "== gzip -9 压缩 raw（$(nproc) 线程）"
gzip -9 -c "$RAW" > "$RAW_GZ"
gzip -t "$RAW_GZ" || { echo "!! $RAW_GZ 不是完整 gzip"; exit 1; }
ls -lh "$RAW_GZ" "$QCOW" | awk '{print "  ", $9, $5}'
sha256sum "$RAW_GZ" "$QCOW"
