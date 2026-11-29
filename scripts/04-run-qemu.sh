#!/bin/bash
# 04-run-qemu.sh — 在 QEMU 里启动 AgentOS，抓串口日志 + VGA 截图
#
# 用法：04-run-qemu.sh [秒数]
set -euo pipefail

ROOTFS=${ROOTFS:-/home/user/agentos/rootfs}
IMG=${IMG:-/home/user/agentos/agentos-m1.img}
WAIT=${1:-25}
SERIAL=/tmp/ago-serial.log
MON=/tmp/ago-mon.sock
SHOT=${SHOT:-/tmp/ago-vga.ppm}

KERNEL=$(ls "$ROOTFS"/boot/vmlinuz-* 2>/dev/null | head -1)
INITRD=$(ls "$ROOTFS"/boot/initrd.img-* 2>/dev/null | head -1)
[ -n "$KERNEL" ] && [ -n "$INITRD" ] || { echo "缺少内核或 initrd（先跑 01-rootfs.sh）"; exit 1; }

rm -f "$SERIAL" "$MON" "$SHOT"
qemu-system-x86_64 \
  -m 1024 -smp 2 \
  -kernel "$KERNEL" -initrd "$INITRD" \
  -drive file="$IMG",format=raw,if=virtio \
  -append "root=/dev/vda rw console=ttyS0,115200 init=/opt/agentos/bin/agent-init" \
  -display none -vga std \
  -serial "file:$SERIAL" \
  -monitor "unix:$MON,server,nowait" \
  -daemonize

sleep 4
python3 - "$MON" <<'PY' || true
import socket, sys, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
for _ in range(20):
    try:
        s.connect(sys.argv[1]); break
    except OSError:
        time.sleep(0.3)
s.settimeout(2)
time.sleep(0.5)
s.recv(4096)
s.sendall(b'screendump /tmp/ago-vga.ppm\n')
time.sleep(1.5)
print('screendump sent')
PY

sleep "$WAIT"
python3 - "$MON" <<'PY' || true
import socket, sys, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sys.argv[1]); s.settimeout(1)
s.sendall(b'quit\n')
PY

echo "=== serial (head) ==="
head -30 "$SERIAL" 2>/dev/null || true
echo "=== serial (tail) ==="
tail -12 "$SERIAL" 2>/dev/null || true
ls -l "$SHOT" 2>/dev/null || echo "无 VGA 截图"
