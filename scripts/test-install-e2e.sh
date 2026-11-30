#!/bin/bash
# test-install-e2e.sh —— 装机链回归：ISO 无人值守装机 → BIOS 冷启动 → UEFI 冷启动，逐段断言。
# 本轮（第二十五轮）就是这么验的：新 ISO 608M / p1 34.6M（全量 GPU 固件）/ zstd initrd。
# 用法：bash scripts/test-install-e2e.sh [ISO路径] [目标盘大小GB]
set -u
SRC=$(cd "$(dirname "$0")/.." && pwd)
ISO=${1:-$SRC/build/agentos-live.iso}
GB=${2:-2}
IMG=${TGT_IMG:-/tmp/agotgt.img}
OUT=${OUT:-$SRC/build}
mkdir -p "$OUT"
QEMU="qemu-system-x86_64 -machine q35 -cpu max -m 1536 -smp 2 -display none"

kill_qemu() { for p in $(pgrep -x qemu-system-x86 || true); do kill -9 "$p" 2>/dev/null || true; done; }

[ -f "$ISO" ] || { echo "缺 ISO: $ISO"; exit 1; }
echo "[1/3] 无人值守装机（$ISO → $IMG ${GB}G）"
kill_qemu
rm -f "$IMG"; truncate -s "${GB}G" "$IMG"
rm -f /tmp/ago-inst.log
$QEMU -cdrom "$ISO" -drive file="$IMG",format=raw,if=virtio,cache=unsafe -boot d -no-reboot \
      -serial file:/tmp/ago-inst.log >/dev/null 2>&1 &
for i in $(seq 1 90); do
  grep -qa "install: 完成" /tmp/ago-inst.log 2>/dev/null && break
  grep -qa "panic" /tmp/ago-inst.log 2>/dev/null && { echo "安装 panic"; tail -20 /tmp/ago-inst.log; kill_qemu; exit 1; }
  sleep 4
done
grep -qa "install: 完成" /tmp/ago-inst.log || { echo "安装未完成"; tail -20 /tmp/ago-inst.log; kill_qemu; exit 1; }
grep -a "install:" /tmp/ago-inst.log | tail -8
cp /tmp/ago-inst.log "$OUT/e2e-install.log"

echo "[2/3] BIOS 从装好的盘冷启动"
kill_qemu; rm -f /tmp/ago-bios.log
$QEMU -drive file="$IMG",format=raw,if=virtio,cache=unsafe -serial file:/tmp/ago-bios.log >/dev/null 2>&1 &
for i in $(seq 1 90); do
  grep -qa "interactive ready" /tmp/ago-bios.log 2>/dev/null && break
  grep -qa "panic" /tmp/ago-bios.log 2>/dev/null && { echo "BIOS 启动 panic"; tail -20 /tmp/ago-bios.log; kill_qemu; exit 1; }
  sleep 4
done
grep -qa "interactive ready" /tmp/ago-bios.log || { echo "BIOS 启动未进对话框"; tail -20 /tmp/ago-bios.log; kill_qemu; exit 1; }
grep -a "switch_root: 根分区\|datapart: 数据分区\|fb 已输出\|interactive ready" /tmp/ago-bios.log | tail -4
cp /tmp/ago-bios.log "$OUT/e2e-boot-bios.log"

echo "[3/3] 同一块盘 OVMF UEFI 冷启动"
kill_qemu; rm -f /tmp/ago-uefi.log /tmp/ago-vars.fd
cp /usr/share/OVMF/OVMF_VARS.fd /tmp/ago-vars.fd 2>/dev/null || cp /usr/share/OVMF/OVMF_VARS_4M.ms.fd /tmp/ago-vars.fd
$QEMU -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE.fd \
      -drive if=pflash,format=raw,file=/tmp/ago-vars.fd \
      -drive file="$IMG",format=raw,if=virtio,cache=unsafe -serial file:/tmp/ago-uefi.log >/dev/null 2>&1 &
for i in $(seq 1 90); do
  grep -qa "interactive ready" /tmp/ago-uefi.log 2>/dev/null && break
  grep -qa "panic" /tmp/ago-uefi.log 2>/dev/null && { echo "UEFI 启动 panic"; tail -20 /tmp/ago-uefi.log; kill_qemu; exit 1; }
  sleep 4
done
grep -qa "interactive ready" /tmp/ago-uefi.log || { echo "UEFI 启动未进对话框"; tail -20 /tmp/ago-uefi.log; kill_qemu; exit 1; }
grep -a "BdsDxe\|switch_root: 根分区\|fb 已输出\|interactive ready" /tmp/ago-uefi.log | tail -4
cp /tmp/ago-uefi.log "$OUT/e2e-boot-uefi.log"
kill_qemu
echo "全部通过：安装 / BIOS / UEFI 三段均在 $(basename "$ISO") 上验证"
