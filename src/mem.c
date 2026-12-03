/* mem.c — 记忆与上下文压缩
 *
 * 为什么要压缩：对话框只有 64 行可视历史（UI_MAXLINE），全留着既撑爆窗口，
 * 也会把每轮都塞给模型的"上下文"无限膨胀。做法和真人聊天一样：
 * 早期内容压成一句摘要存进长期记忆（落盘，跨重启），窗口里只留最近的若干行。
 *
 * 压缩策略（两级，先便宜后贵）：
 *   1) 本地摘要：取被压区间的用户提问/关键词 + 首尾，拼一句 300 字节以内的中文摘要；
 *   2) 有引擎时（后续）可换成模型摘要——现在不假装已经有，摘要里会标明是"原文要点"。
 * 记忆文件是 append-only（$AGO_STATE/memory.log），坏一行不影响其它行。
 */
#include "agentos.h"
#include "mem.h"
#include "ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

static const char *state_dir(void)
{
    const char *e = getenv("AGO_STATE");
    if (e && *e) return e;
    if (access("/var/agent", W_OK) == 0) return "/var/agent";
    return "/tmp/agent";
}

static const char *memfile(void)
{
    static char p[300];
    snprintf(p, sizeof(p), "%s/memory.log", state_dir());
    return p;
}

int mem_init(void)
{
    char d[300]; snprintf(d, sizeof(d), "%s", state_dir());
    for (char *s = d + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(d, 0755); *s = '/'; }
    mkdir(d, 0755);
    FILE *f = fopen(memfile(), "a");
    if (f) fclose(f);
    return mem_count();
}

int mem_count(void)
{
    FILE *f = fopen(memfile(), "r");
    if (!f) return 0;
    char l[600]; int n = 0;
    while (fgets(l, sizeof(l), f)) if (l[0]) n++;
    fclose(f);
    return n;
}

int mem_add(const char *summary)
{
    if (!summary || !*summary) return -1;
    mem_init();
    /* 同一句摘要不重复追加：压缩可能反复触发，append-only 不等于无限重复。 */
    FILE *rf = fopen(memfile(), "r");
    if (rf) {
        char l[600];
        while (fgets(l, sizeof(l), rf)) {
            char body[600] = "";
            long ts = 0;
            if (sscanf(l, "%ld\t%599[^\n]", &ts, body) == 2 && !strcmp(body, summary)) {
                fclose(rf);
                logline("mem: 摘要已存在，跳过重复写入");
                return 0;
            }
        }
        fclose(rf);
    }
    FILE *f = fopen(memfile(), "a");
    if (!f) { logline("mem: 写入失败 %s", memfile()); return -1; }
    fprintf(f, "%ld\t%s\n", (long)time(NULL), summary);
    fflush(f);
    fsync(fileno(f));                 /* 记忆必须在电源丢失后还在，不能只留在页缓存 */
    fclose(f);
    logline("mem: 记录 %.120s", summary);
    return 0;
}

int mem_list(char *out, size_t cap, int limit)
{
    FILE *f = fopen(memfile(), "r");
    if (!f) { snprintf(out, cap, "AI> 还没有记忆（对话超过 26 行会自动压缩存一条）"); return 0; }
    static char lines[200][600]; int n = 0;
    char l[600];
    while (fgets(l, sizeof(l), f) && n < 200) {
        l[strcspn(l, "\r\n")] = 0;
        if (l[0]) snprintf(lines[n++], 600, "%s", l);
    }
    fclose(f);
    if (!n) { snprintf(out, cap, "AI> 记忆为空"); return 0; }
    size_t used = snprintf(out, cap, "AI> 记忆 %d 条：\n", n);
    int from = n > limit ? n - limit : 0;
    for (int i = from; i < n && used + 300 < cap; i++) {
        char ts[32] = "";
        long t = 0; char body[600] = "";
        if (sscanf(lines[i], "%ld\t%599[^\n]", &t, body) != 2) continue;
        struct tm *tm = localtime(&t);
        if (tm) strftime(ts, sizeof(ts), "%m-%d %H:%M", tm);
        used += snprintf(out + used, cap - used, "AI> %s %s\n", ts, body);
    }
    return n;
}

int mem_search(const char *kw, char *out, size_t cap)
{
    if (!kw || !*kw) { snprintf(out, cap, "AI> 用法：/recall 关键词"); return 0; }
    FILE *f = fopen(memfile(), "r");
    if (!f) { snprintf(out, cap, "AI> 没有记忆文件"); return 0; }
    size_t used = 0; int hit = 0;
    char l[600];
    used += snprintf(out + used, cap - used, "AI> 含 \"%s\" 的记忆：\n", kw);
    while (fgets(l, sizeof(l), f) && used + 300 < cap) {
        if (!strcasestr(l, kw)) continue;
        l[strcspn(l, "\r\n")] = 0;
        used += snprintf(out + used, cap - used, "AI> %s\n", l);
        hit++;
    }
    fclose(f);
    if (!hit) snprintf(out + used, cap - used, "AI> 没有匹配（/memory 看全部）");
    logline("mem: 检索 \"%s\" 命中 %d", kw, hit);
    return hit;
}

/* 中文没有空格，整句 strcasestr 很难命中“用户喜欢蓝色”这类记忆：
 * 这里在整句精确命中之外，再加中文二字片段和英文单词的相关度评分。
 * 不引入向量库/外部模型，纯本地、可解释，也不会把记忆变成不可控的“猜”。 */
static const unsigned char *mem_next_char(const unsigned char *p)
{
    if (!p || !*p) return p;
    if (*p < 0x80) return p + 1;
    if ((*p & 0xE0) == 0xC0) return p + 2;
    if ((*p & 0xF0) == 0xE0) return p + 3;
    if ((*p & 0xF8) == 0xF0) return p + 4;
    return p + 1;
}

static int mem_bytes_has(const char *body, const char *needle, size_t n)
{
    if (!body || !needle || !n) return 0;
    size_t bl = strlen(body);
    if (n > bl) return 0;
    for (size_t i = 0; i + n <= bl; i++)
        if (!memcmp(body + i, needle, n)) return 1;
    return 0;
}

static int mem_score(const char *body, const char *query)
{
    if (!body || !query || !*query) return 0;
    if (strcasestr(body, query)) return 100;

    int score = 0;
    /* 英文/数字词：长度 >=2 才参与，避免 "a" 这种噪声。 */
    const unsigned char *p = (const unsigned char *)query;
    while (*p) {
        if (isalnum(*p)) {
            const unsigned char *b = p;
            while (*p && (isalnum(*p) || *p == '_')) p++;
            if (p - b >= 2) {
                char w[64];
                size_t n = (size_t)(p - b);
                if (n >= sizeof(w)) n = sizeof(w) - 1;
                memcpy(w, b, n); w[n] = 0;
                if (strcasestr(body, w)) score += 2;
            }
            continue;
        }
        p++;
    }

    /* 中文二字片段：只在两个字符都是多字节时生成，ASCII 不重复算。 */
    p = (const unsigned char *)query;
    while (*p) {
        const unsigned char *a = p;
        const unsigned char *b = mem_next_char(p);
        if (*b && *a >= 0x80 && *b >= 0x80) {
            const unsigned char *c = mem_next_char(b);
            size_t n = (size_t)(c - a);
            char pair[16];
            if (n < sizeof(pair)) {
                memcpy(pair, a, n); pair[n] = 0;
                if (mem_bytes_has(body, pair, n)) score++;
            }
        }
        p = b;
    }
    return score;
}

/* 给 provider 的长期记忆片段：优先按当前问题做相关性命中；
 * 没有命中时退最近 4 条（模型仍能看到用户长期偏好，而不是完全丢掉记忆）。 */
int mem_context(const char *query, char *out, size_t cap)
{
    if (!out || cap < 64) return 0;
    out[0] = 0;
    FILE *f = fopen(memfile(), "r");
    if (!f) return 0;
    char hit[16][600], last[4][600];
    int hs[16] = {0};
    int nh = 0, nl = 0;
    char l[600];
    while (fgets(l, sizeof(l), f)) {
        l[strcspn(l, "\r\n")] = 0;
        if (!l[0]) continue;
        if (nl < 4) snprintf(last[nl], sizeof(last[0]), "%s", l);
        else {
            for (int k = 0; k < 3; k++) snprintf(last[k], sizeof(last[0]), "%s", last[k + 1]);
            snprintf(last[3], sizeof(last[0]), "%s", l);
        }
        nl++;

        char body[600] = "";
        long ts = 0;
        if (sscanf(l, "%ld\t%599[^\n]", &ts, body) != 2)
            snprintf(body, sizeof(body), "%s", l);
        int score = (query && *query) ? mem_score(body, query) : 0;
        if (score <= 0) continue;
        /* 只保留得分最高的 16 条；同分按文件顺序稳定。 */
        int pos = nh;
        if (nh == 16) {
            int min = 0;
            for (int i = 1; i < 16; i++) if (hs[i] < hs[min]) min = i;
            if (score <= hs[min]) continue;
            pos = min;
            for (int i = min; i < 15; i++) {
                snprintf(hit[i], sizeof(hit[i]), "%s", hit[i + 1]);
                hs[i] = hs[i + 1];
            }
            nh = 15;
        }
        while (pos > 0 && hs[pos - 1] < score) {
            snprintf(hit[pos], sizeof(hit[pos]), "%s", hit[pos - 1]);
            hs[pos] = hs[pos - 1];
            pos--;
        }
        snprintf(hit[pos], sizeof(hit[pos]), "%s", l);
        hs[pos] = score;
        if (nh < 16) nh++;
    }
    fclose(f);
    if (!nh) {
        int have = nl > 4 ? 4 : nl;
        for (int i = 0; i < have && nh < 4; i++)
            snprintf(hit[nh++], sizeof(hit[0]), "%s", last[i]);
    }
    if (!nh) return 0;
    size_t used = snprintf(out, cap, "【长期记忆】\n");
    for (int i = 0; i < nh && used + 80 < cap; i++) {
        char body[600] = "";
        long ts = 0;
        if (sscanf(hit[i], "%ld\t%599[^\n]", &ts, body) != 2)
            snprintf(body, sizeof(body), "%s", hit[i]);
        used += snprintf(out + used, cap - used, "- %s\n", body);
    }
    logline("mem: 注入长期记忆 %d 条（query=%.40s，最高分=%d）", nh,
            query ? query : "", nh ? hs[0] : 0);
    return nh;
}


int ctx_compress(unsigned char *hist_base, int maxline, int textsz, int *n, int keep)
{
    if (!n || *n <= keep + 4) return 0;
    int cut = *n - keep;
    char sum[420] = "";
    size_t used = 0;
    int users = 0, ais = 0;
    for (int i = 0; i < cut && used + 60 < sizeof(sum); i++) {
        const char *t = (const char *)hist_base + (size_t)i * (size_t)textsz;
        if (!*t) continue;
        if (strncmp(t, "你>", 3) == 0) users++;
        else if (strncmp(t, "AI>", 3) == 0) ais++;
        /* 只摘"用户问了什么"，AI 的长回复不进摘要，否则摘要会跟原文一样长 */
        if (strncmp(t, "你>", 3) && strncmp(t, "AI>", 3)) continue;
        if (strncmp(t, "AI>", 3) == 0) continue;
        used += snprintf(sum + used, sizeof(sum) - used, "%s%.48s; ", users > 1 ? " / " : "", t + 4);
    }
    (void)maxline;
    if (!sum[0]) snprintf(sum, sizeof(sum), "（%d 轮对话，无有效用户提问）", cut / 2);
    char rec[600];
    snprintf(rec, sizeof(rec), "[压缩 %d 行 | 用户%d AI%d] %s", cut, users, ais, sum);
    mem_add(rec);

    /* 窗口内左移：删掉最早 cut 行 */
    for (int i = cut; i < *n; i++) {
        char *dst = (char *)hist_base + (size_t)(i - cut) * (size_t)textsz;
        char *src = (char *)hist_base + (size_t)i * (size_t)textsz;
        memcpy(dst, src, (size_t)textsz);
    }
    *n -= cut;
    logline("ctx: 压缩 %d 行 → 记忆（剩 %d 行）", cut, *n);
    return cut;
}
