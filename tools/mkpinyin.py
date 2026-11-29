#!/usr/bin/env python3
"""mkpinyin.py — 由 pinyin-data 生成 AgentOS 拼音输入法表

输入：pinyin.txt（形如  U+4E00: yī, jī  # 一）
输出：pinyin.tsv（形如  yi<TAB>一衣依伊医...），每音节最多 12 字
只保留 CJK 基本区，去掉声调，合并同音节。
"""
import argparse, sys, unicodedata, collections

def strip_tone(s):
    s = unicodedata.normalize('NFD', s)
    return ''.join(c for c in s if not unicodedata.combining(c)).lower()

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--in', dest='inp', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--max-per', type=int, default=12)
    ap.add_argument('--freq', default=None, help='单字词频表：每行 字<TAB>次数')
    a = ap.parse_args()

    freq = {}
    if a.freq:
        with open(a.freq, encoding='utf-8') as f:
            for line in f:
                p = line.rstrip('\n').split('\t')
                if len(p) == 2 and p[0]:
                    try:
                        freq[p[0]] = int(p[1])
                    except ValueError:
                        pass

    table = collections.OrderedDict()
    kept = 0
    with open(a.inp, encoding='utf-8') as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith('#'):
                continue
            head, _, rest = line.partition(':')
            if not head.startswith('U+'):
                continue
            cp = int(head[2:].split()[0], 16)
            if not (0x4E00 <= cp <= 0x9FA5):
                continue
            pys = rest.split('#')[0].strip()
            if not pys:
                continue
            char = chr(cp)
            for py in pys.split(','):
                py = strip_tone(py.strip())
                if not py or not py.isalpha():
                    continue
                lst = table.setdefault(py, [])
                if char not in lst:
                    lst.append(char)

    # 按词频排序，保留前 max-per 个（没有频率数据的排最后）
    with open(a.out, 'w', encoding='utf-8') as f:
        total = 0
        for py, chars in table.items():
            chars.sort(key=lambda c: -freq.get(c, 0))
            top = chars[:a.max_per]
            total += len(top)
            f.write(f'{py}\t{"".join(top)}\n')
    print(f'{a.out}: syllables={len(table)} chars={total} freq={"on" if freq else "off"}')

if __name__ == '__main__':
    main()
