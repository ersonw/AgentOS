#!/usr/bin/env python3
"""mkfont.py — 把 TTF 栅格化成 AgentOS 位图字体（AGF1）

用法：
  mkfont.py --ttf <ttf> --cell 8x16  --size 12 --ranges 0x20-0x7E --out font/latin8x16.fnt
  mkfont.py --ttf <ttf> --cell 16x16 --size 15 --ranges 0x3000-0x303F,0x4E00-0x9FFF,0xFF00-0xFF5E \
            --out font/cjk16.fnt
"""
import argparse, struct, sys
from PIL import Image, ImageDraw, ImageFont

def parse_ranges(s):
    out = []
    for part in s.split(','):
        part = part.strip()
        if not part:
            continue
        if '-' in part:
            a, b = part.split('-')
            out.append((int(a, 0), int(b, 0)))
        else:
            out.append((int(part, 0), int(part, 0)))
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--ttf', required=True)
    ap.add_argument('--cell', required=True, help='WxH')
    ap.add_argument('--size', type=int, required=True)
    ap.add_argument('--ranges', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--threshold', type=int, default=70)
    ap.add_argument('--dx', type=int, default=0)
    ap.add_argument('--dy', type=int, default=0)
    args = ap.parse_args()

    cw, ch = (int(v) for v in args.cell.lower().split('x'))
    font = ImageFont.truetype(args.ttf, args.size)
    rowb = (cw + 7) // 8
    glyph_len = ch * rowb

    cps = []
    for a, b in parse_ranges(args.ranges):
        cps.extend(range(a, b + 1))
    cps = sorted(set(cps))

    bitmaps = bytearray()
    index = []
    rendered = 0
    for cp in cps:
        ch_img = Image.new('L', (cw, ch), 0)
        d = ImageDraw.Draw(ch_img)
        try:
            d.text((args.dx, args.dy), chr(cp), font=font, fill=255)
        except Exception:
            pass
        px = ch_img.load()
        covered = False
        buf = bytearray(glyph_len)
        for y in range(ch):
            for x in range(cw):
                if px[x, y] >= args.threshold:
                    buf[y * rowb + (x >> 3)] |= (0x80 >> (x & 7))
                    covered = True
        if not covered and cp != 0x20:
            continue          # 空格单独保留在 ASCII 里，其余空字形丢弃
        index.append((cp, len(bitmaps)))
        bitmaps.extend(buf)
        rendered += 1

    with open(args.out, 'wb') as f:
        f.write(b'AGF1')
        f.write(struct.pack('<IIII', cw, ch, len(index), len(bitmaps)))
        for cp, off in index:
            f.write(struct.pack('<II', cp, off))
        f.write(bitmaps)

    print(f'{args.out}: cell={cw}x{ch} glyphs={rendered} bytes={len(bitmaps)} '
          f'total={8 + 8 * len(index) + len(bitmaps)}')

if __name__ == '__main__':
    main()
