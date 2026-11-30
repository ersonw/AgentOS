/* sched.c — 定时唤醒（仓库级能力，不是 UI 装饰）
 *
 * 形态：
 *   /timer <时长> [提示语]   一轮倒计时，到点把提示语当成一条用户输入跑一遍
 *   /every <时长> <提示语>   周期任务（最简单的 cron：固定间隔）
 * 持久化：$AGO_STATE/schedule.tsv（/var/agent 可写就落盘，重启后按 next 时间补跑），
 * 一切都用真实 epoch 秒，不做"开机后重新计时"这种骗人的实现。
 */
#include "agentos.h"
#include "sched.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

typedef struct { char kind[8]; long secs; time_t next; char prompt[400]; } job_t;
static job_t g_j[32];
static int g_n;

static const char *state_dir(void)
{
    const char *e = getenv("AGO_STATE");
    if (e && *e) return e;
    if (access("/var/agent", W_OK) == 0) return "/var/agent";
    return "/tmp/agent";
}

static const char *path(void)
{
    static char p[300];
    snprintf(p, sizeof(p), "%s/schedule.tsv", state_dir());
    return p;
}

static void mkdirs(const char *d)
{
    char t[300];
    snprintf(t, sizeof(t), "%s", d);
    for (char *s = t + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(t, 0755); *s = '/'; }
    mkdir(t, 0755);
}

static void save(void)
{
    mkdirs(state_dir());
    FILE *f = fopen(path(), "w");
    if (!f) { logline("sched: 保存任务表失败 %s", path()); return; }
    for (int i = 0; i < g_n; i++)
        fprintf(f, "%s\t%ld\t%ld\t%s\n", g_j[i].kind, g_j[i].secs, (long)g_j[i].next, g_j[i].prompt);
    fclose(f);
}

int sched_init(void)
{
    g_n = 0;
    FILE *f = fopen(path(), "r");
    if (!f) { logline("sched: 无历史任务（%s）", path()); return 0; }
    char line[600];
    while (fgets(line, sizeof(line), f) && g_n < 32) {
        line[strcspn(line, "\r\n")] = 0;
        job_t *j = &g_j[g_n];
        char k[16], p[400];
        long secs = 0, next = 0;
        if (sscanf(line, "%15s %ld %ld %399[^\n]", k, &secs, &next, p) < 4) continue;
        snprintf(j->kind, sizeof(j->kind), "%s", k);
        j->secs = secs; j->next = (time_t)next;
        snprintf(j->prompt, sizeof(j->prompt), "%s", p);
        g_n++;
    }
    fclose(f);
    logline("sched: 载入 %d 条任务（%s）", g_n, path());
    return g_n;
}

static int add(const char *kind, long secs, const char *prompt)
{
    if (secs < 1) secs = 1;
    if (g_n >= 32) { logline("sched: 任务表满"); return -1; }
    job_t *j = &g_j[g_n++];
    snprintf(j->kind, sizeof(j->kind), "%s", kind);
    j->secs = secs;
    j->next = time(NULL) + secs;
    snprintf(j->prompt, sizeof(j->prompt), "%s", prompt);
    save();
    logline("sched: 新增 %s %lds → %ld（提示：%s）", kind, secs, (long)j->next, prompt);
    return 0;
}

int sched_add_once(long secs, const char *prompt) { return add("once", secs, prompt); }
int sched_add_every(long secs, const char *prompt) { return add("every", secs, prompt); }

int sched_count(void) { return g_n; }

long sched_next_in(time_t now)
{
    long best = -1;
    for (int i = 0; i < g_n; i++) {
        long d = (long)(g_j[i].next - now);
        if (d < 0) d = 0;
        if (best < 0 || d < best) best = d;
    }
    return best;
}

int sched_due(time_t now, char *out, size_t cap, long *secs)
{
    for (int i = 0; i < g_n; i++) {
        if (g_j[i].next > now) continue;
        snprintf(out, cap, "%s", g_j[i].prompt);
        if (secs) *secs = g_j[i].secs;
        if (!strcmp(g_j[i].kind, "every")) {
            /* 周期任务：按 epoch 往前推，落后多轮也只补一次，避免开机瞬间堆几百条 */
            long k = (long)((now - g_j[i].next) / g_j[i].secs) + 1;
            g_j[i].next += (time_t)(k * g_j[i].secs);
        } else {
            g_j[i] = g_j[g_n - 1];
            g_n--;
        }
        save();
        return 1;
    }
    return 0;
}

int sched_list(char *out, size_t cap)
{
    size_t used = 0;
    if (!g_n) { snprintf(out, cap, "AI> 没有定时任务（/timer 5m 你好 或 /every 1h 汇报）"); return 0; }
    used += snprintf(out + used, cap - used, "AI> 定时任务 %d 条：\n", g_n);
    time_t now = time(NULL);
    for (int i = 0; i < g_n && used + 300 < cap; i++) {
        long d = (long)(g_j[i].next - now); if (d < 0) d = 0;
        used += snprintf(out + used, cap - used, "AI> %d) %s 每%lds 下次+%lds：%.40s\n",
                         i + 1, g_j[i].kind, g_j[i].secs, d, g_j[i].prompt);
    }
    return g_n;
}

int sched_del(int idx)
{
    if (idx < 1 || idx > g_n) return -1;
    g_j[idx - 1] = g_j[g_n - 1];
    g_n--; save();
    return 0;
}
