#!/bin/bash
# 05d-firmware.sh —— 按 modinfo 真实声明收集 GPU 固件，落到 build/firmware/（保持 amdgpu/…、i915/…、nvidia/… 目录结构）
# 数据源：pop-os/linux-firmware（GitHub raw 可达；优先取 .bin，其次 .bin.xz，内核 CONFIG_FW_LOADER_COMPRESS_XZ=y 支持）
# 选的 AMD 家族用 REAL 体积决定（见 build/round23/fw-sizes.txt）：polaris10/11/12 + vega10/12/20 + psp；i915 与 nouveau 全量。
set -u
KMOD=${KMOD:-/home/user/agentos/rootfs-clean/lib/modules/6.1.0-50-amd64}
OUT=${OUT:-build/firmware}
RAW=${RAW:-https://raw.githubusercontent.com/pop-os/linux-firmware/master}
AMD_FAMILIES=${AMD_FAMILIES:-"polaris10 polaris11 polaris12 vega10 vega12 vega20 psp"}
mkdir -p "$OUT"

names=$(mktemp)
for m in amdgpu i915 nouveau; do
  ko=$(find "$KMOD/kernel/drivers" -name "$m.ko" | head -1)
  [ -n "$ko" ] && /sbin/modinfo -F firmware "$ko" 2>/dev/null | sort -u
done > "$names"
echo "模组声明的固件条目: $(wc -l < "$names")"

fetch_one() {
  src="$1"; out="$2"
  for v in "$RAW/$src" "$RAW/$src.xz"; do
    code=$(curl -sS -L -o "$out.tmp" -w '%{http_code}' "$v")
    if [ "$code" = 200 ]; then
      if [ "$v" = "$RAW/$src.xz" ]; then mv "$out.tmp" "$out.xz"; else mv "$out.tmp" "$out"; fi
      return 0
    fi
  done
  rm -f "$out.tmp"
  return 1
}
export -f fetch_one
export RAW

ok=0 miss=0
while read -r n; do
  case "$n" in
    amdgpu/*)
      if [ "$AMD_FAMILIES" != all ]; then
        fam=$(basename "$n"); fam=${fam%%_*}
        hit=0
        for f in $AMD_FAMILIES; do [ "$fam" = "$f" ] && hit=1; done
        [ $hit = 1 ] || continue
      fi ;;
  esac
  mkdir -p "$OUT/$(dirname "$n")"
  if [ -f "$OUT/$n" ] || [ -f "$OUT/$n.xz" ]; then ok=$((ok+1)); continue; fi
  if fetch_one "$n" "$OUT/$n"; then ok=$((ok+1)); else miss=$((miss+1)); echo "缺: $n"; fi
done < "$names"
rm -f "$names"
echo "固件就绪 $ok 个，缺失 $miss 个；体积 $(du -sh "$OUT" | cut -f1) → $OUT"
