/* tasks.c — 子 agent 任务注册表（第六十二轮）
 * 见 tasks.h 的注释：父进程只负责起进程、回收结果、汇报；推理在子进程里跑，
 * 所以在 >=4 核（引擎 slots>=2）时两条提问是真正并发的，而不是排在一个对话框后面。
 */
#include "tasks.h"
#include "agentos.h"
#include "engine.h"
#include <sys/wait.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>

eng_proc_t g_ep;                 /* 全局引擎句柄：子 agent 与父 UI 共用一个已就绪的引擎 */

static task_t g_tasks[TASK_MAX];
static int    g_nt = 0;
static int    g_next_id = 1;
static char   g_base[64] = "";   /* 结果落盘根目录：/var/agent/tasks 或 /tmp/.agent-tasks */

/* 第六十二轮实测：live/整盘 squashfs 启动时根是只读 squashfs，/var/agent 根本不存在，
 * mkdir 失败 → 子 agent 写不出结果 → 父进程回收成 0 字节。这里按顺序挑第一个能写的目录，
 * 并把它固定下来（fork 的子进程继承同一个值，父子读到同一路径）。 */
static const char *task_base(void)
{
    if (g_base[0]) return g_base;
    const char *cands[] = { "/var/agent/tasks", "/tmp/.agent-tasks" };
    for (size_t i = 0; i < sizeof(cands)/sizeof(cands[0]); i++) {
        if (mkdir(cands[i], 0755) != 0 && errno != EEXIST) continue;
        char probe[128];
        snprintf(probe, sizeof(probe), "%s/.probe", cands[i]);
        FILE *f = fopen(probe, "w");
        if (!f) continue;
        fputs("ok", f); fclose(f); unlink(probe);
        snprintf(g_base, sizeof(g_base), "%s", cands[i]);
        logline("子任务结果目录 = %s", g_base);
        return g_base;
    }
    snprintf(g_base, sizeof(g_base), "/tmp");
    logline("!! 没有可写的子任务结果目录，退到 /tmp");
    return g_base;
}

static const char *task_dir(int id, char *buf, size_t cap)
{
    snprintf(buf, cap, "%s/t%d", task_base(), id);
    return buf;
}

int task_running(void)
{
    int n = 0;
    for (int i = 0; i < g_nt; i++) if (g_tasks[i].state == 0) n++;
    return n;
}

int task_spawn(const char *prompt, const char *model, int threads, long wait_ms)
{
    if (!prompt || !*prompt) return -2;
    if (g_nt >= TASK_MAX) return -3;

    int id = g_next_id++;
    char dir[96];
    task_dir(id, dir, sizeof(dir));
    mkdir(dir, 0755);

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        /* ---- 子 agent ---- */
        char *A = calloc(1, 2048);
        if (!A) _exit(30);
        int n = engine_ask(&g_ep, model ? model : "", prompt, 96, threads,
                           A, 2048, wait_ms);
        char path[128];
        snprintf(path, sizeof(path), "%s/out.txt", dir);
        FILE *f = fopen(path, "w");
        if (f) {
            fwrite(A, 1, n > 0 ? (size_t)n : 0, f);
            fputs("\n", f);
            fclose(f);
        }
        snprintf(path, sizeof(path), "%s/meta.txt", dir);
        f = fopen(path, "w");
        if (f) {
            fprintf(f, "id=%d\nprompt=%s\nbytes=%d\nengine=%s\n", id, prompt, n,
                    getenv("GGML_BACKEND_PATH") ? getenv("GGML_BACKEND_PATH") : "-");
            fclose(f);
        }
        logline("子 agent t%d 结束 bytes=%d", id, n);
        free(A);
        _exit(n > 0 ? 0 : 1);
    }

    /* ---- 父：登记 ---- */
    task_t *t = &g_tasks[g_nt++];
    memset(t, 0, sizeof(*t));
    t->id = id; t->pid = pid; t->state = 0; t->t0 = (long)ETICK();
    snprintf(t->prompt, sizeof(t->prompt), "%s", prompt);
    logline("子 agent t%d 起 pid=%d prompt=\"%.60s\"（在跑 %d 个）", id, (int)pid, prompt, task_running());
    return id;
}

void task_poll(ui_state_t *s, fb_t *fb, text_t *tx, int have_font)
{
    int changed = 0;
    for (int i = 0; i < g_nt; i++) {
        task_t *t = &g_tasks[i];
        if (t->state != 0) continue;
        int st = 0;
        pid_t r = waitpid(t->pid, &st, WNOHANG);
        if (r != t->pid) continue;

        t->t1 = (long)ETICK();
        int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
        t->state = ok ? 1 : 2;
        char dir[96], path[128];
        task_dir(t->id, dir, sizeof(dir));
        snprintf(path, sizeof(path), "%s/out.txt", dir);
        FILE *f = fopen(path, "r");
        if (f) {
            size_t n = fread(t->out, 1, sizeof(t->out) - 1, f);
            t->out[n] = 0;
            t->bytes = (int)n;
            fclose(f);
        }
        if (!ok && !t->out[0])
            snprintf(t->out, sizeof(t->out), "(子 agent 异常退出 status=%d，日志见 /var/agent/tasks/t%d/out.txt)", st, t->id);

        char line[720];
        snprintf(line, sizeof(line), "AI> [子任务 t%d] 完成 %ld ms，%d 字节：%.500s",
                 t->id, t->t1 - t->t0, t->bytes, t->out);
        for (char *q = line; *q; q++) if (*q == '\n') *q = ' ';
        ui_hist_add(s, line, t->state == 1 ? C_TEXT : C_WARN);
        logline("子任务 t%d 回收 state=%d dt=%ldms bytes=%d", t->id, t->state, t->t1 - t->t0, t->bytes);
        changed = 1;
    }
    if (changed) {
        ui_set_status(s, "就绪 - 子任务 %d 个在跑", task_running());
        if (have_font) ui_render(fb, tx, s);
    }
}

int task_list(char *buf, size_t cap)
{
    size_t o = 0; o += snprintf(buf + o, cap - o, "子 agent 任务：%d 个（在跑 %d）\n", g_nt, task_running());
    for (int i = 0; i < g_nt && o < cap; i++) {
        task_t *t = &g_tasks[i];
        const char *st = t->state == 0 ? "运行中" : (t->state == 1 ? "完成" : "失败");
        o += snprintf(buf + o, cap - o, "  t%d %s pid=%d %ld ms %d 字节 — %.60s\n",
                      t->id, st, (int)t->pid, (t->state ? t->t1 - t->t0 : 0), t->bytes, t->prompt);
    }
    return (int)o;
}
