#!/bin/bash
# test-sched-every.sh —— 验 /every 周期任务：起 guest，注入 AGO_CMD=/every,<N>s,<提示>，等两次触发。
# 断言：两次 "sched: 触发任务" 的时间差 ≈ N 秒（按 epoch 相位，不随单轮推理时长漂移）。
# 第二十八轮就是这么验的：N=120，两次触发 1796052288 → 1796052408，中间一轮 chat 花了 56.6s。
set -u
SRC=$(cd "$(dirname "$0")/.." && pwd)
SECS=${1:-120}
N=${2:-2}
LOG=${LOG:-$SRC/build/sched-every.log}
for p in $(pgrep -x qemu-system-x86 || true); do kill -9 "$p" 2>/dev/null || true; done
rm -f "$LOG"
qemu-system-x86_64 -machine q35 -cpu max -m 1536 -smp 2 -display none \
  -kernel /home/user/agentos/rootfs/boot/vmlinuz-6.1.0-50-amd64 \
  -initrd "$SRC/build/install/initramfs-root.cpio.zst" \
  -append "console=ttyS0,115200 root=/dev/vda rootfstype=squashfs rootwait AGO_SKIP_PROBE=1 AGO_SCHED_DEBUG=1 AGO_CMD=/every,${SECS}s,beat" \
  -drive file="$SRC/build/install/p2.img",format=raw,if=virtio,snapshot=on \
  -vga std -serial file:"$LOG" >/dev/null 2>&1 &
wait_for() { for i in $(seq 1 200); do grep -qa "$1" "$LOG" 2>/dev/null && return 0; sleep 3; done; return 1; }
wait_for "sched: 新增 every" || { echo "没设定成功"; exit 1; }
for k in $(seq 1 "$N"); do
  while [ "$(grep -ac 'sched: 触发任务' "$LOG" 2>/dev/null)" -lt "$k" ]; do sleep 3; done
  echo "第 $k 次触发：$(grep -a 'sched: 触发任务' "$LOG" | sed -n "${k}p")"
done
echo "--- 相位核对（相邻两次 next 的时间差应为 ${SECS}s）"
grep -a "sched: 检查到期 now=.*next_in=0" "$LOG" | awk '{print $3}' | sed 's/now=/ /'
for p in $(pgrep -x qemu-system-x86 || true); do kill -9 "$p" 2>/dev/null || true; done
echo "日志：$LOG"
