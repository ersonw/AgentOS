#!/usr/bin/env python3
"""mergefont.py — 往已有的 AGF1 位图字体里补一段码位（不动原有符号的字形）

用法:
  # 1. 先用 mkfont.py 把要补的段栅格化成临时字体（同一个 cell 尺寸）
  python3 tools/mkfont.py --ttf /usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf \
      --cell 8x16 --size 12 --ranges 0xA0-0xFF --out /tmp/latin1.fnt
  # 2. 合并进主字体（原有 0x20-0x7E 的位图逐字节不变，只多出新的码位）
  python3 tools/mergefont.py font/latin8x16.fnt /tmp/latin1.fnt font/latin8x16-merged.fnt

为什么合并而不是整份重生成：重生成会换掉 ASCII 字形（不同 TTF/不同 size 渲染出来
的笔画粗细不一致），界面排版会跟着变；合并只补缺的码位，视觉上可回归。
"""
import struct, sys

MAGIC = b'AGF1'


def load(path):
    with open(path, 'rb') as f:
        if f.read(4) != MAGIC:
            raise SystemExit('%s: 不是 AGF1' % path)
        w, h, n, bitlen = struct.unpack('<4I', f.read(16))
        recs = [struct.unpack('<2I', f.read(8)) for _ in range(n)]
        bits = f.read(bitlen)
    gb = h * ((w + 7) // 8)
    entries = {}
    for cp, off in recs:
        entries[cp] = bits[off:off + gb]
    return w, h, entries


def main():
    if len(sys.argv) != 4:
        raise SystemExit('用法: mergefont.py <base.fnt> <extra.fnt> <out.fnt>')
    base, extra, out = sys.argv[1:]
    w, h, ea = load(base)
    w2, h2, eb = load(extra)
    if (w, h) != (w2, h2):
        raise SystemExit('cell 尺寸不同: %s %dx%d vs %dx%d' % (extra, w2, h2, w, h))
    added = 0
    for cp, g in eb.items():
        if cp not in ea:
            ea[cp] = g
            added += 1
    gb = h * ((w + 7) // 8)
    cps = sorted(ea)
    recs, blob, off = [], b'', 0
    for cp in cps:
        recs.append((cp, off))
        blob += ea[cp].ljust(gb, b'\x00')[:gb]
        off += gb
    with open(out, 'wb') as f:
        f.write(MAGIC)
        f.write(struct.pack('<4I', w, h, len(cps), len(blob)))
        for cp, o in recs:
            f.write(struct.pack('<2I', cp, o))
        f.write(blob)
    print('合并: %s(%d) + %s(%d) -> %s(%d 个码位，新增 %d)'
          % (base, len(ea) - added, extra, len(eb), out, len(cps), added))


if __name__ == '__main__':
    main()
