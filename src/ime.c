/* ime.c — 拼音输入法：最长前缀音节切分 + 组合候选
 * 表格式（UTF-8 文本）：  ni<TAB>你尼呢泥妮
 * 由 tools/mkpinyin.py 从 pinyin-data 生成。 */
#include "agentos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int load_table(ime_t *im, const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[8192];
    int cap = 0;
    ime_entry_t *tab = NULL;
    int n = 0;

    while (fgets(line, sizeof(line), fp)) {
        char *tabp = strchr(line, '\t');
        if (!tabp) continue;
        *tabp = 0;
        char *chars = tabp + 1;
        size_t l = strlen(chars);
        while (l && (chars[l - 1] == '\n' || chars[l - 1] == '\r')) chars[--l] = 0;
        if (!*chars) continue;
        if (n >= cap) {
            cap = cap ? cap * 2 : 512;
            tab = realloc(tab, (size_t)cap * sizeof(ime_entry_t));
        }
        tab[n].syllable = strdup(line);
        tab[n].chars = strdup(chars);
        n++;
    }
    fclose(fp);
    im->tab = tab; im->ntab = n;
    return n;
}

int ime_load(ime_t *im, const char *path)
{
    memset(im, 0, sizeof(*im));
    return load_table(im, path);
}

void ime_reset(ime_t *im)
{
    im->buf[0] = 0; im->ncand = 0; im->sel = 0;
}

static const ime_entry_t *find_syl(const ime_t *im, const char *s, size_t len)
{
    for (int i = 0; i < im->ntab; i++) {
        if (strlen(im->tab[i].syllable) == len && strncmp(im->tab[i].syllable, s, len) == 0)
            return &im->tab[i];
    }
    return NULL;
}

/* 取 UTF-8 第一个字符 */
static void first_utf8(const char *s, char *out, size_t cap)
{
    size_t n = 1;
    unsigned char c = (unsigned char)s[0];
    if (c >= 0xF0) n = 4;
    else if (c >= 0xE0) n = 3;
    else if (c >= 0xC0) n = 2;
    if (n >= cap) n = cap - 1;
    memcpy(out, s, n);
    out[n] = 0;
}

/* 取第 k 个 UTF-8 字符（0 基） */
static int nth_utf8(const char *s, int k, char *out, size_t cap)
{
    int idx = 0;
    while (*s && idx < k) {
        unsigned char c = (unsigned char)*s;
        int n = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
        s += n; idx++;
    }
    if (!*s) return 0;
    first_utf8(s, out, cap);
    return 1;
}

static int rebuild(ime_t *im)
{
    im->ncand = 0; im->sel = 0;
    const char *p = im->buf;
    if (!*p) return 0;

    /* 贪心最长前缀切分（音节最长 6 字母） */
    char parts[8][8];
    int np = 0;
    while (*p && np < 8) {
        size_t remaining = strlen(p);
        size_t trylen = remaining > 6 ? 6 : remaining;
        for (; trylen >= 1; trylen--) {
            if (find_syl(im, p, trylen)) break;
        }
        if (trylen < 1) break;                 /* 无法切分，保持现状 */
        memcpy(parts[np], p, trylen);
        parts[np][trylen] = 0;
        np++;
        p += trylen;
    }
    if (*p) return 0;                          /* 剩余无法切分 */

    if (np == 1) {
        const ime_entry_t *e = find_syl(im, parts[0], strlen(parts[0]));
        if (!e) return 0;
        char tmp[24];
        for (int i = 0; i < IME_MAXCAND && nth_utf8(e->chars, i, tmp, sizeof(tmp)); i++) {
            snprintf(im->cand[im->ncand++], 24, "%s", tmp);
        }
        return im->ncand;
    }

    /* 多音节：候选 1 = 各音节首选字组合 */
    char combo[24] = {0};
    int ok = 1;
    for (int i = 0; i < np; i++) {
        const ime_entry_t *e = find_syl(im, parts[i], strlen(parts[i]));
        char c1[8];
        if (!e || !nth_utf8(e->chars, 0, c1, sizeof(c1))) { ok = 0; break; }
        strncat(combo, c1, sizeof(combo) - strlen(combo) - 1);
    }
    if (ok) snprintf(im->cand[im->ncand++], 24, "%s", combo);

    /* 候选 2..9 = 第一个音节的同音字（保留其后按首选补齐） */
    const ime_entry_t *e0 = find_syl(im, parts[0], strlen(parts[0]));
    if (e0) {
        char rest[24] = {0};
        for (int i = 1; i < np; i++) {
            const ime_entry_t *e = find_syl(im, parts[i], strlen(parts[i]));
            char c1[8];
            if (e && nth_utf8(e->chars, 0, c1, sizeof(c1)))
                strncat(rest, c1, sizeof(rest) - strlen(rest) - 1);
        }
        char tmp[8];
        for (int i = 0; i < IME_MAXCAND && im->ncand < IME_MAXCAND &&
                        nth_utf8(e0->chars, i, tmp, sizeof(tmp)); i++) {
            char full[24];
            snprintf(full, sizeof(full), "%s%s", tmp, rest);
            snprintf(im->cand[im->ncand++], 24, "%s", full);
        }
    }
    return im->ncand;
}

int ime_feed(ime_t *im, char ch)
{
    if (ch < 'a' || ch > 'z') return 0;
    size_t l = strlen(im->buf);
    if (l + 1 >= sizeof(im->buf)) return 0;
    im->buf[l] = ch; im->buf[l + 1] = 0;
    return rebuild(im);
}

int ime_backspace(ime_t *im)
{
    size_t l = strlen(im->buf);
    if (!l) return 0;
    im->buf[l - 1] = 0;
    if (!rebuild(im)) { im->ncand = 0; }
    return 1;
}

const char *ime_pick(ime_t *im, int idx)
{
    static char out[24];
    if (idx < 0 || idx >= im->ncand) return NULL;
    snprintf(out, sizeof(out), "%s", im->cand[idx]);
    ime_reset(im);
    return out;
}

const char *ime_top(ime_t *im)
{
    if (!im->ncand) return NULL;
    return ime_pick(im, 0);
}
