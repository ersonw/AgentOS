/* tasks.c — 子 agent 任务注册表（第六十二轮）
 * 见 tasks.h 的注释：父进程只负责起进程、回收结果、汇报；推理在子进程里跑，
 * 所以在 >=4 核（引擎 slots>=2）时两条提问是真正并发的，而不是排在一个对话框后面。
 */
#include "tasks.h"
#include "agentos.h"
#include "engine.h"
#include "tool.h"
#include <ctype.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
#include <signal.h>

eng_proc_t g_ep;                 /* 全局引擎句柄：子 agent 与父 UI 共用一个已就绪的引擎 */
int g_engine_in_child = 0;       /* 第六十三轮：子进程置 1，engine 的重启分支据此改走"请求父进程" */
static int g_child_id = 0;       /* 子进程里自己的任务号（写给 restart.req 用） */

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

int task_count(void) { return g_nt; }

int task_running(void)
{
    int n = 0;
    for (int i = 0; i < g_nt; i++) if (g_tasks[i].state == 0) n++;
    return n;
}


/* ---------- 第六十四轮：子 agent 内的工具循环 ----------
 * 第六十二/六十三轮的子 agent 只会"一问一答"：它没法自己看系统状态，
 * 于是回答里全是猜的。这里给它两条真实通路：
 *   A) 确定性预执行：prompt 形如 "!<命令> -- <问题>" 时先把命令跑掉，输出塞进上下文；
 *   B) 模型驱动：模型回复里出现独立一行 "RUN: <命令>" 就执行，再把结果喂回去（最多 TASK_TOOL_ROUNDS 轮）。
 * 执行走 tool.c 的 tool_sh（fork+exec，有超时、有输出上限），所以不会把子 agent 挂死。
 * 全部往返都写 trace.txt，父进程只读 out.txt（最终答复），避免 UI 行被工具输出糊住。
 */
#define TASK_TOOL_ROUNDS 3
#define TASK_TOOL_CAP    1400       /* 单次工具输出给模型的字符上限 */
#define TASK_CTX_CAP     6000

static const char *TASK_SYS =
    "你可以执行系统命令。规则：\n"
    "1) 需要系统信息时，只输出一行：RUN: <一条 shell 命令>\n"
    "2) 收到执行结果后直接给最终答复，不要再说 RUN。\n";

/* 从模型回复里收集 "RUN: xxx" 行（一次最多 max 条，去重）：
 * 模型（实测 qwen2.5-0.5b）经常一口气给两条 RUN，只取第一条等于丢掉它想要的第二问。 */
static int task_collect_runs(const char *ans, char cmd[][300], int max)
{
    int nc = 0;
    const char *p = ans;
    while (p && *p && nc < max) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        size_t skip = 0;
        while (skip < len && (p[skip] == ' ' || p[skip] == '\t')) skip++;
        if (len - skip >= 4 && !strncasecmp(p + skip, "RUN:", 4)) {
            const char *q = p + skip + 4;
            while (q < p + len && (*q == ' ' || *q == '\t' || *q == '`')) q++;
            size_t cl = 0;
            while (q < p + len && cl + 1 < 300) {
                char c = *q++;
                if (c == '`') break;
                cmd[nc][cl++] = c;
            }
            while (cl && (cmd[nc][cl-1] == ' ' || cmd[nc][cl-1] == '\r')) cl--;
            cmd[nc][cl] = 0;
            if (cl) {
                int dup = 0;
                for (int i = 0; i < nc; i++) if (!strcmp(cmd[i], cmd[nc])) dup = 1;
                if (!dup) nc++;
            }
        }
        p = nl ? nl + 1 : NULL;
    }
    return nc;
}

/* 子 agent 主循环：预执行 !命令 → 多轮 engine_ask（带 RUN 工具轮）→ 写 out.txt/trace.txt。
 * 返回最终答复字节数；引擎要求重启时返回 -2（调用方以退出码 3 结束）。 */
static int task_child_agent(const char *prompt, const char *model, int threads, long wait_ms, int id)
{
    char dir[96];
    task_dir(id, dir, sizeof(dir));
    char tpath[128], opath[128];
    snprintf(tpath, sizeof(tpath), "%s/trace.txt", dir);
    snprintf(opath, sizeof(opath), "%s/out.txt", dir);
    FILE *tr = fopen(tpath, "w");

    char *ctx = calloc(1, TASK_CTX_CAP);
    char *ans = calloc(1, 2600);
    char *tbuf = calloc(1, 2000);
    if (!ctx || !ans || !tbuf) { if (tr) fclose(tr); return -1; }

    /* 第九十五轮：把可调用技能清单塞进系统提示。用户要求“应用即技能、所有命令
     * 都能调用”：清单不写死，按 apps/bin + /opt/agentos/bin 现场扫描；没有任何
     * 说明的命令，第一次 RUN 之前先用 --help 探测并落盘成 skill。 */
    char sys[1800], cat[1200];
    skills_catalog(cat, sizeof(cat));
    snprintf(sys, sizeof(sys),
             "%s\n可用技能（应用即技能）：%s\n"
             "内置斜杠命令只列出说明、不能直接 RUN；应用/可执行命令一律 RUN: <命令>。\n"
             "第一次用到没有 skill 说明的命令时，先 RUN: <命令> --help，系统会把它写成 skill。",
             TASK_SYS, cat);

    const char *question = prompt;
    int tools = 0;
    /* A) 确定性预执行： "!<命令> -- <问题>" */
    if (prompt[0] == '!') {
        const char *sep = strstr(prompt, " -- ");
        char cmd[300];
        size_t n = sep ? (size_t)(sep - prompt - 1) : strlen(prompt + 1);
        if (n >= sizeof(cmd)) n = sizeof(cmd) - 1;
        memcpy(cmd, prompt + 1, n); cmd[n] = 0;
        char pbuf[800];
        if (skills_ensure(cmd, pbuf, sizeof(pbuf)) == 0 && pbuf[0])
            logline("子 agent t%d skill：%.120s", id, pbuf);
        tool_result_t *r = tool_sh(cmd, tbuf, 1800, 30000);
        snprintf(ctx + strlen(ctx), TASK_CTX_CAP - strlen(ctx),
                 "[工具 #%d] $ %s\n退出码=%d 耗时=%ldms%s\n%.*s\n",
                 ++tools, cmd, r->rc, r->ms, r->truncated ? "（输出已截断）" : "",
                 TASK_TOOL_CAP, tbuf);
        if (tr) fprintf(tr, "== 预执行 $ %s (rc=%d %ldms)\n%.*s\n", cmd, r->rc, r->ms, 1800, tbuf);
        question = sep ? sep + 4 : "(只执行命令，然后简述结果)";
        logline("子 agent t%d 预执行 $%.120s rc=%d %ldms", id, cmd, r->rc, r->ms);
    }

    int n = -1;
    for (int round = 0; round < TASK_TOOL_ROUNDS; round++) {
        char *q = calloc(1, 1024 + TASK_CTX_CAP);
        if (!q) break;
        if (ctx[0])
            snprintf(q, 1024 + TASK_CTX_CAP, "%s\n问题：%s\n已执行的工具结果：\n%s\n请根据以上结果给出最终答复。",
                     sys, question, ctx);
        else
            snprintf(q, 1024 + TASK_CTX_CAP, "%s\n问题：%s", sys, question);
        n = engine_ask(&g_ep, model ? model : "", q, 96, threads, ans, 2600, wait_ms);
        free(q);
        if (n == -2) { free(ctx); free(ans); free(tbuf); if (tr) { fputs("== 需要父进程重启引擎\n", tr); fclose(tr); } return -2; }
        if (n <= 0) {
            if (tr) fprintf(tr, "== 第%d轮 engine_ask 失败 n=%d\n", round + 1, n);
            break;
        }
        ans[2600-1] = 0;
        if (tr) fprintf(tr, "== 第%d轮答复（%d 字节）\n%s\n", round + 1, n, ans);

        char cmds[3][300];
        int nc = (round + 1 < TASK_TOOL_ROUNDS) ? task_collect_runs(ans, cmds, 3) : 0;
        if (nc > 0) {
            for (int ci = 0; ci < nc; ci++) {
                if (strlen(ctx) + 400 > TASK_CTX_CAP) break;   /* 上下文满了就别再塞，免得撑爆引擎 */
                char pbuf[800];
                if (skills_ensure(cmds[ci], pbuf, sizeof(pbuf)) == 0 && pbuf[0])
                    logline("子 agent t%d skill：%.120s", id, pbuf);
                tool_result_t *r = tool_sh(cmds[ci], tbuf, 1800, 30000);
                snprintf(ctx + strlen(ctx), TASK_CTX_CAP - strlen(ctx),
                         "[工具 #%d] $ %s\n退出码=%d 耗时=%ldms%s\n%.*s\n",
                         ++tools, cmds[ci], r->rc, r->ms, r->truncated ? "（输出已截断）" : "",
                         TASK_TOOL_CAP, tbuf);
                if (tr) fprintf(tr, "== 执行 $ %s (rc=%d %ldms)\n%.*s\n", cmds[ci], r->rc, r->ms, 1800, tbuf);
                logline("子 agent t%d 第%d轮要求 RUN，执行 $%.120s rc=%d %ldms", id, round + 1, cmds[ci], r->rc, r->ms);
            }
            continue;
        }
        break;   /* 没有工具请求 = 终答 */
    }

    if (n <= 0) {
        /* 第六十四轮：失败也要留下原因。以前只写 trace，父进程只报"0 字节异常退出"，
         * 到底连不上 / 上下文超限 / tokenize 失败全看不出，只能重来一遍瞎猜。 */
        FILE *f = fopen(opath, "w");
        if (f) { fprintf(f, "(子 agent 没拿到答复 n=%d) %s\n", n, ans); fclose(f); }
        logline("子 agent t%d 失败 n=%d 原因：%.160s", id, n, ans);
    }
    if (n > 0) {
        FILE *f = fopen(opath, "w");
        if (f) { fwrite(ans, 1, (size_t)n, f); fputs("\n", f); fclose(f); }
        char mp[128];
        snprintf(mp, sizeof(mp), "%s/meta.txt", dir);
        f = fopen(mp, "w");
        if (f) {
            char pl[200]; snprintf(pl, sizeof(pl), "%s", prompt); tool_line(pl);
            fprintf(f, "id=%d\nprompt=%s\nbytes=%d\ntools=%d\nengine=%s\n", id, pl, n, tools,
                    getenv("GGML_BACKEND_PATH") ? getenv("GGML_BACKEND_PATH") : "-");
            fclose(f);
        }
        logline("子 agent t%d 答复 %d 字节，工具 %d 次", id, n, tools);
    }
    if (tr) fclose(tr);
    free(ctx); free(ans); free(tbuf);
    return n > 0 ? n : -1;
}

/* 第七十二轮：整条 prompt 落盘。
 * registry.txt 里只有 127 字符的摘要，跨重启续跑要原样重起子 agent，
 * 拿摘要当 prompt 会让"续跑"变成"换一个问题"。所以每个任务目录里单独存一份全文。 */
static int task_write_prompt(int id, const char *prompt)
{
    char dir[96], p[128];
    task_dir(id, dir, sizeof(dir));
    /* 第七十五轮实测抓到的真坑：task_spawn 先写 prompt.txt、再 task_fork_agent 里才 mkdir，
     * 于是第一次起的任务目录还不存在 → open 失败 → 第七十二轮的"全文 prompt.txt"从来没落过盘，
     * 续跑只剩 registry 里那 127 字摘要（等于换了个问题），本轮的开机自动续跑也就永远不敢续。
     * 这里自己先把目录建出来。 */
    if (mkdir(dir, 0755) != 0 && errno != EEXIST)
        logline("!! 子任务 t%d 建不了目录 %s errno=%d", id, dir, errno);
    snprintf(p, sizeof(p), "%s/prompt.txt", dir);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { logline("!! 子任务 t%d 写不了 prompt.txt（%s）", id, p); return -1; }
    size_t n = strlen(prompt);
    ssize_t w = write(fd, prompt, n);
    fsync(fd); close(fd); sync();
    if (w != (ssize_t)n) { logline("!! t%d prompt.txt 只写了 %d/%d B", id, (int)w, (int)n); return -1; }
    return 0;
}

static int task_read_prompt(int id, char *buf, size_t cap)
{
    char dir[96], p[128];
    task_dir(id, dir, sizeof(dir));
    snprintf(p, sizeof(p), "%s/prompt.txt", dir);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    size_t n = 0;
    if (cap > 1) n = fread(buf, 1, cap - 1, f);
    buf[n] = 0;
    fclose(f);
    return (int)n;
}

/* ---------- 第七十四轮：子 agent 与引擎 slots 的并发闸门 ----------
 * 引擎只有 slots 个并发槽（默认 2）。原先 /task 来几个就 fork 几个，4 个任务一起
 * 挤 2 个槽 → 每个请求都在引擎里排队，谁也等不到，还占满前台对话的槽。
 * 闸门：同时在跑的子 agent 数 ≤ AGO_TASK_MAX_PAR（默认 = slots-1，留一槽给对话），
 * 超出的记成状态 5「排队」，进程还没 fork（不占内存/句柄），等有槽空出来再起。 */
int task_max_par(void)
{
    const char *e = getenv("AGO_TASK_MAX_PAR");
    if (e) {
        int v = atoi(e);
        if (v > 0) return v;
        if (v == 0) return TASK_MAX;       /* 0 = 显式关掉闸门（老行为） */
    }
    /* 第七十七轮：不再假设 slots=2 —— 直接问引擎实际开了几路。
     * 1.5B 在 2GB 机器上引擎会收到 1 路，闸门必须跟着收，否则两个 agent 挤一个槽。 */
    int slots = engine_slots_effective();
    if (slots <= 1) return 1;
    return slots - 1;                      /* 默认 1：一个跑、其余排队 */
}

static pid_t task_fork_agent(int id, const char *prompt, const char *model, int threads, long wait_ms)
{
    char dir[96];
    task_dir(id, dir, sizeof(dir));
    mkdir(dir, 0755);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        (void)dir;
        /* ---- 子 agent ---- */
        g_engine_in_child = 1;       /* 第六十三轮：别在子进程里 engine_stop 父进程在用的引擎 */
        g_child_id = id;
        /* 第六十四轮：不再是一问一答，走 task_child_agent（预执行 !命令 + RUN 工具轮 + 落 trace） */
        int n = task_child_agent(prompt, model, threads, wait_ms, id);
        int req = 0;
        {   char rp[128];
            snprintf(rp, sizeof(rp), "%s/restart.req", dir);
            req = access(rp, F_OK) == 0;
        }
        logline("子 agent t%d 结束 bytes=%d restart_req=%d", id, n, req);
        _exit(req ? 3 : (n > 0 ? 0 : 1));   /* 3 = 请父进程重启引擎后重跑 */
    }

    return pid;
}

int task_spawn(const char *prompt, const char *model, int threads, long wait_ms)
{
    if (!prompt || !*prompt) return -2;
    if (g_nt >= TASK_MAX) return -3;

    int id = g_next_id++;
    char dir[96];
    task_dir(id, dir, sizeof(dir));
    task_write_prompt(id, prompt);

    task_t *t = &g_tasks[g_nt];
    memset(t, 0, sizeof(*t));
    t->id = id; t->threads = threads; t->wait_ms = wait_ms; t->tries = 1;
    snprintf(t->prompt, sizeof(t->prompt), "%s", prompt);
    snprintf(t->model, sizeof(t->model), "%s", model ? model : "");

    if (task_running() >= task_max_par()) {          /* 槽满了：先登记成排队，不 fork */
        t->pid = 0;
        t->state = TASK_ST_QUEUED;
        g_nt++;
        task_save();
        logline("子 agent t%d 排队（在跑 %d/%d，槽位空出自动开始）", id, task_running(), task_max_par());
        return id;
    }
    pid_t pid = task_fork_agent(id, prompt, model, threads, wait_ms);
    if (pid < 0) return -1;
    t->pid = pid; t->state = 0; t->t0 = (long)ETICK();
    g_nt++;
    task_save();
    logline("子 agent t%d 起 pid=%d prompt=\"%.60s\"（在跑 %d/%d）", id, (int)pid, prompt, task_running(), task_max_par());
    return id;
}

int task_state_of(int id)
{
    for (int i = 0; i < g_nt; i++) if (g_tasks[i].id == id) return g_tasks[i].state;
    return -1;
}

int task_kick_queue(ui_state_t *s)
{
    int started = 0;
    for (int i = 0; i < g_nt; i++) {
        task_t *t = &g_tasks[i];
        if (t->state != TASK_ST_QUEUED) continue;
        if (task_running() >= task_max_par()) break;
        pid_t pid = task_fork_agent(t->id, t->prompt, t->model, t->threads, t->wait_ms);
        if (pid < 0) { logline("排队任务 t%d fork 失败 errno=%d", t->id, errno); t->state = 2;
                       snprintf(t->out, sizeof(t->out), "(排队后 fork 失败 errno=%d)", errno); continue; }
        t->pid = pid; t->state = 0; t->t0 = (long)ETICK();
        started++;
        logline("排队任务 t%d 开工 pid=%d（在跑 %d/%d）", t->id, (int)pid, task_running(), task_max_par());
        if (s) { char l[200]; snprintf(l, sizeof(l), "AI> 排队中的 t%d 已开工（槽位空出）", t->id); ui_hist_add(s, l, C_TEXT); }
    }
    if (started) task_save();
    return started;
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
        int need_restart = WIFEXITED(st) && WEXITSTATUS(st) == 3;
        char dir[96], path[128];
        task_dir(t->id, dir, sizeof(dir));
        snprintf(path, sizeof(path), "%s/meta.txt", dir);
        FILE *mf = fopen(path, "r");
        if (mf) {
            char ln[220];
            while (fgets(ln, sizeof(ln), mf))
                if (sscanf(ln, "tools=%d", &t->tools) == 1) break;
            fclose(mf);
        }
        snprintf(path, sizeof(path), "%s/out.txt", dir);
        FILE *f = fopen(path, "r");
        if (f) {
            size_t n = fread(t->out, 1, sizeof(t->out) - 1, f);
            t->out[n] = 0;
            t->bytes = (int)n;
            fclose(f);
        }
        if (need_restart) {
            /* 第六十三轮：子 agent 撞到"变体装载超时"，它只写了 restart.req，
             * 真正停/起引擎由父进程做（否则父子抢同一个 engine pid）。 */
            char dir0[96], rp[128];
            task_dir(t->id, dir0, sizeof(dir0));
            snprintf(rp, sizeof(rp), "%s/restart.req", dir0);
            t->restart_req = 1; t->state = 2;
            logline("子任务 t%d 请求换基线重启引擎（restart.req 命中）", t->id);
            ui_hist_add(s, "AI> 子 agent 报告引擎装载卡住，正在换基线重启引擎…", C_WARN);
            if (t->tries >= 2) {
                /* 已经重试过一次还卡在同一处：别再无限循环，明确失败让用户看见 */
                t->state = 2;
                snprintf(t->out, sizeof(t->out), "(变体后端装载两次都超时，已放弃；/task retry %d 可再试)", t->id);
                ui_hist_add(s, "AI> 子任务连续两次卡在引擎装载，已放弃（可 /task retry 再试）", C_WARN);
                logline("子任务 t%d 重试次数用尽，放弃", t->id);
                task_save();
                changed = 1;
                continue;
            }
            engine_force_base_cpu();     /* 父进程自己的环境也要切，否则重起的子 agent 又撞同堵墙 */
            engine_stop(&g_ep);
            memset(&g_ep, 0, sizeof(g_ep)); g_ep.master = -1;
            if (engine_start(&g_ep, t->model, t->threads, 120000) == 0) {
                char line[300];
                int nid = task_spawn(t->prompt, t->model, t->threads, t->wait_ms);
                if (nid > 0) {
                    g_tasks[g_nt - 1].tries = t->tries + 1;
                    snprintf(line, sizeof(line), "AI> 引擎已换基线，原任务重起为 t%d（第 %d 次尝试）", nid, t->tries + 1);
                } else snprintf(line, sizeof(line), "AI> 引擎已换基线，但任务重起失败 rc=%d", nid);
                ui_hist_add(s, line, C_TEXT);
                logline("%s", line + 4);
            } else {
                snprintf(t->out, sizeof(t->out), "(换基线后引擎仍起不来 status=%d)", g_eng_status);
                ui_hist_add(s, "AI> 换基线后引擎仍起不来，任务放弃", C_WARN);
            }
            task_save();
            changed = 1;
            continue;
        }
        t->state = ok ? 1 : 2;
        t->signo = WIFSIGNALED(st) ? WTERMSIG(st) : 0;
        if (!ok && !t->out[0])
            snprintf(t->out, sizeof(t->out), "(子 agent 异常退出 status=%d%s，日志见 %s/t%d/out.txt)",
                     st, t->signo ? " 被信号打断" : "", task_base(), t->id);

        char line[720];
        snprintf(line, sizeof(line), "AI> [子任务 t%d] 完成 %ld ms，%d 字节，工具 %d 次：%.480s",
                 t->id, t->t1 - t->t0, t->bytes, t->tools, t->out);
        for (char *q = line; *q; q++) if (*q == '\n') *q = ' ';
        ui_hist_add(s, line, t->state == 1 ? C_TEXT : C_WARN);
        logline("子任务 t%d 回收 state=%d dt=%ldms bytes=%d signo=%d", t->id, t->state,
                t->t1 - t->t0, t->bytes, t->signo);
        task_save();
        changed = 1;
    }
    /* 有任务收尾、或者本来就躺着排队任务 —— 都按闸门放出来。
     * 第七十五轮补：第七十四轮这里只看 changed，于是"开机恢复出来的排队任务"
     * （以及本轮新增的自动续跑）根本没有任务收尾事件，永远等不到开工。 */
    int queued = 0;
    for (int i = 0; i < g_nt; i++) if (g_tasks[i].state == TASK_ST_QUEUED) { queued = 1; break; }
    if (changed || queued) {
        if (task_kick_queue(s)) changed = 1;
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
        const char *st;
        switch (t->state) {
        case 0: st = "运行中"; break;
        case 1: st = "完成"; break;
        case 2: st = "失败"; break;
        case 3: st = "已取消"; break;
        case TASK_ST_INTERRUPTED: st = "中断(重启)"; break;
        case TASK_ST_QUEUED: st = "排队(等槽位)"; break;
        default: st = "未知"; break;
        }
        o += snprintf(buf + o, cap - o, "  t%d %s pid=%d %ld ms %d 字节 工具%d次 第%d次 — %.60s\n",
                      t->id, st, (int)t->pid, (t->state ? t->t1 - t->t0 : 0), t->bytes, t->tools, t->tries, t->prompt);
    }
    return (int)o;
}

/* ---------- 第六十三轮：取消 / 重试 / 持久化 / 子进程侧重启请求 ---------- */

int task_stop(int id, ui_state_t *s)
{
    for (int i = 0; i < g_nt; i++) {
        task_t *t = &g_tasks[i];
        if (t->id != id) continue;
        if (t->state == TASK_ST_QUEUED) {          /* 排队中的还没 fork，直接撤掉 */
            t->state = 3; t->t1 = (long)ETICK();
            snprintf(t->out, sizeof(t->out), "(排队中被取消，未开始推理)");
            task_save();
            logline("子任务 t%d 排队中已取消（未 fork）", id);
            if (s) { char l[160]; snprintf(l, sizeof(l), "AI> t%d 已从队列里撤掉", id); ui_hist_add(s, l, C_TEXT); }
            return 0;
        }
        if (t->state != 0) return -2;
        if (kill(t->pid, SIGKILL) != 0 && errno != ESRCH) {
            logline("/task stop t%d kill 失败 errno=%d", id, errno);
            return -3;
        }
        int st = 0;
        waitpid(t->pid, &st, 0);          /* 阻塞回收：刚杀掉，必然立刻返回 */
        t->t1 = (long)ETICK();
        t->state = 3;
        t->signo = WIFSIGNALED(st) ? WTERMSIG(st) : 0;
        char dir[96], path[128];
        task_dir(t->id, dir, sizeof(dir));
        snprintf(path, sizeof(path), "%s/out.txt", dir);
        FILE *f = fopen(path, "r");
        if (f) {
            size_t n = fread(t->out, 1, sizeof(t->out) - 1, f);
            t->out[n] = 0; t->bytes = (int)n; fclose(f);
        }
        logline("子任务 t%d 已取消 dt=%ldms 已产出 %d 字节 signo=%d", id, t->t1 - t->t0,
                t->bytes, t->signo);
        if (s) {
            char line[400];
            snprintf(line, sizeof(line), "AI> [子任务 t%d] 已取消（跑了 %ld ms，已产出 %d 字节）",
                     id, t->t1 - t->t0, t->bytes);
            ui_hist_add(s, line, C_WARN);
        }
        task_save();
        return 0;
    }
    return -1;
}

int task_retry(int id, ui_state_t *s)
{
    for (int i = 0; i < g_nt; i++) {
        task_t *t = &g_tasks[i];
        if (t->id != id) continue;
        if (t->state == 0) return -4;     /* 还在跑，先 stop */
        /* 第七十二轮：跨重启恢复的任务，display 的 prompt 只有 127 字符，
         * 真正的全文在 t<id>/prompt.txt —— 续跑必须用全文，否则等于换了个问题 */
        char full[512];
        const char *pp = t->prompt;
        if (task_read_prompt(id, full, sizeof(full)) > 0 && full[0]) pp = full;
        int nid = task_spawn(pp, t->model, t->threads, t->wait_ms);
        if (nid > 0) g_tasks[g_nt - 1].tries = t->tries + 1;
        if (s && nid > 0) {
            char line[300];
            snprintf(line, sizeof(line), "AI> [子任务 t%d] 按原 prompt 重起为 t%d（第 %d 次）",
                     id, nid, t->tries + 1);
            ui_hist_add(s, line, C_ACCENT);
        }
        return nid;
    }
    return -1;
}

void task_save(void)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/registry.txt", task_base());
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "# v1 nt=%d\n", g_nt);
    for (int i = 0; i < g_nt; i++) {
        task_t *t = &g_tasks[i];
        char pr[128];
        snprintf(pr, sizeof(pr), "%s", t->prompt);
        for (char *q = pr; *q; q++) if (*q == '\n' || *q == '\t') *q = ' ';
        fprintf(f, "%d\t%d\t%d\t%ld\t%d\t%s\n", t->id, t->state, t->tries,
                t->state ? t->t1 - t->t0 : 0, t->bytes, pr);
    }
    fflush(f);
    fsync(fileno(f));          /* 第七十二轮：E204 同款——只 fclose 会留「inode 在、size=0」的空注册表 */
    fclose(f);
    sync();
}

int task_dump_prev(char *buf, size_t cap)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/registry.txt", task_base());
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t o = 0;
    char ln[256];
    while (fgets(ln, sizeof(ln), f) && o < cap) {
        if (ln[0] == '#') continue;
        int id, st, tries, bytes; long dt;
        char pr[128] = "";
        if (sscanf(ln, "%d\t%d\t%d\t%ld\t%d\t%127[^\n]", &id, &st, &tries, &dt, &bytes, pr) < 5) continue;
        const char *sst = st == 0 ? "中断(上次运行未回收)" : (st == 1 ? "完成" : (st == 3 ? "已取消" : "失败"));
        o += snprintf(buf + o, cap - o, "  上次 t%d %s %ld ms %d 字节 第%d次 — %.60s\n",
                      id, sst, dt, bytes, tries, pr);
    }
    fclose(f);
    return (int)o;
}

/* ---------- 第七十二轮：跨重启续跑 ----------
 * 缺陷：父进程（PID1）一死，子 agent 立刻变孤儿——更糟的是重启之后 g_tasks 是空的，
 * registry.txt 里那条 state=0 的记录只在 /tasks 里显示成"中断(上次运行未回收)"，
 * 既没有任务号可 retry（内存里没有），prompt 也只有 127 字符的摘要（拿摘要重跑 = 换了个问题）。
 * 这里把 registry 真正读回内存：state 0 一律记成"中断"（可直接 /task retry），
 * prompt 从每任务目录的 prompt.txt 取全文，已产出的 out.txt 也带回来给用户看。 */
int task_restore(ui_state_t *s, const char *model, int threads, long wait_ms)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/registry.txt", task_base());
    FILE *f = fopen(path, "r");
    if (!f) return 0;

    char ln[512];
    int restored = 0, interrupted = 0, resumed = 0;
    /* 第七十五轮：开机自动续跑。默认开，AGO_TASK_AUTO_RESUME=0 关掉。
     * 续跑不是直接 fork：只是把状态改成"排队"，交给开机的第一次 task_poll 按闸门放出来
     * （第七十四轮的闸门、留一个槽给对话、slots=1 时也只跑一个，全都不用再写一遍）。 */
    int auto_resume = 1;
    {   const char *v = getenv("AGO_TASK_AUTO_RESUME");
        if (v && v[0] == '0' && !v[1]) auto_resume = 0;
    }
    while (fgets(ln, sizeof(ln), f) && g_nt < TASK_MAX) {
        if (ln[0] == '#') continue;
        int id, st, tries, bytes; long dt;
        char pr[200] = "";
        if (sscanf(ln, "%d\t%d\t%d\t%ld\t%d\t%199[^\n]", &id, &st, &tries, &dt, &bytes, pr) < 5) continue;
        task_t *t = &g_tasks[g_nt];
        memset(t, 0, sizeof(*t));
        t->id = id;
        t->pid = 0;
        /* 上次没回收 = 中断（与失败区分开）；排队中（5）说明它根本没开跑，原样留成排队，
         * 开机的第一次 task_poll 就会按闸门把它放出来 —— 不能标成"中断"骗用户去 retry。 */
        t->state = (st == 0) ? TASK_ST_INTERRUPTED : st;
        t->tries = tries > 0 ? tries : 1;
        t->t1 = dt;
        t->threads = threads;
        t->wait_ms = wait_ms;
        snprintf(t->model, sizeof(t->model), "%s", model ? model : "");

        char full[512];
        int have_full = task_read_prompt(id, full, sizeof(full)) > 0;
        if (have_full)
            snprintf(t->prompt, sizeof(t->prompt), "%s", full);   /* 全文不太可能超过 127，超了也算有内容 */
        else
            snprintf(t->prompt, sizeof(t->prompt), "%s", pr);

        char dir[96], op[128];
        task_dir(id, dir, sizeof(dir));
        snprintf(op, sizeof(op), "%s/out.txt", dir);
        FILE *of = fopen(op, "r");
        if (of) {
            size_t n = fread(t->out, 1, sizeof(t->out) - 1, of);
            t->out[n] = 0; t->bytes = (int)n;
            fclose(of);
        }
        if (st == 0) {
            /* 第七十五轮：能续就续。
             * 敢续的前提是 prompt.txt 里有全文——只有 registry 里那 127 字摘要的话，
             * 续跑等于换了个问题，宁可留给用户手动 /task retry。
             * 已经连续中断 3 次的不再每次开机都拉起来，免得一条坏任务永远占一个槽。 */
            if (auto_resume && have_full && t->tries < 3) {
                t->state = TASK_ST_QUEUED;
                t->tries++;
                resumed++;
                logline("自动续跑：t%d 转排队（第 %d 次尝试，prompt %d 字节）", id, t->tries, (int)strlen(t->prompt));
                char note[300];
                snprintf(note, sizeof(note),
                         "\n(上次运行被系统重启打断，已产出 %d 字节；开机自动续跑中，第 %d 次尝试)",
                         t->bytes, t->tries);
                size_t have = strlen(t->out);
                if (have + strlen(note) + 1 < sizeof(t->out)) strcat(t->out, note);
                else snprintf(t->out, sizeof(t->out), "%s", note + 1);
            } else {
                interrupted++;
                char note[300];
                if (auto_resume && !have_full)
                    snprintf(note, sizeof(note),
                             "\n(上次运行被打断，但没有 prompt.txt 全文，不敢拿摘要重跑；/task retry %d 手动续跑)", id);
                else if (auto_resume && t->tries >= 3)
                    snprintf(note, sizeof(note),
                             "\n(上次运行被打断（已连续中断 %d 次，不再自动续跑）；/task retry %d 手动再试)", t->tries, id);
                else
                    snprintf(note, sizeof(note),
                             "\n(上次运行中被系统重启打断，已产出 %d 字节；/task retry %d 可续跑)", t->bytes, id);
                size_t have = strlen(t->out);
                if (have + strlen(note) + 1 < sizeof(t->out)) strcat(t->out, note);
                else snprintf(t->out, sizeof(t->out), "%s", note + 1);
            }
        }
        if (id >= g_next_id) g_next_id = id + 1;
        g_nt++;
        restored++;
    }
    fclose(f);
    if (restored)
        logline("跨重启恢复注册表 %d 条（其中被打断 %d 条、自动续跑 %d 条）", restored, interrupted + resumed, resumed);
    if (s && restored) {
        char line[320];
        snprintf(line, sizeof(line),
                 "AI> 已恢复 %d 个子任务记录（被打断 %d 个：自动续跑 %d 个、待 /task retry 的 %d 个；/tasks 查看）",
                 restored, interrupted + resumed, resumed, interrupted);
        ui_hist_add(s, line, (interrupted || resumed) ? C_WARN : C_TEXT);
        if (resumed) {
            char l2[240];
            snprintf(l2, sizeof(l2), "AI> 开机自动续跑 %d 个（AGO_TASK_AUTO_RESUME=0 可关）；/task stop <号> 可撤", resumed);
            ui_hist_add(s, l2, C_ACCENT);
        }
    }
    return restored;
}

const char *task_child_reqpath(void)
{
    static char rp[128];
    snprintf(rp, sizeof(rp), "%s/t%d/restart.req", task_base(), g_child_id);
    return rp;
}

int task_child_write_req(void)
{
    const char *p = task_child_reqpath();
    FILE *f = fopen(p, "w");
    if (!f) { logline("!! 子进程写不了 restart.req（%s）", p); return -1; }
    fputs("want=base\n", f);
    fclose(f);
    logline("子 agent 写下 restart.req（%s），由父进程执行换基线重启", p);
    return 0;
}
