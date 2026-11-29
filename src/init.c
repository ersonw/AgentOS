/* init.c — AgentOS PID 1（agent-init）
 *
 * 职责（按顺序，之后永不返回）：
 *   1. 挂载 /var/agent、/models（失败不致命，只记日志）
 *   2. 探测 ggml 后端（调 llama-cli --list-devices）
 *   3. 打开帧缓冲（无 /dev/fb0 时降级为离屏 + 串口日志）
 *   4. 进入 agent 主循环（事件 → 决策 → 分派 → 审计）
 */
#include "agentos.h"
#include "ui.h"
#include "engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <stdarg.h>

#define SHARE "/opt/agentos/share"
#define ETICK() ((uint64_t)(clock() / (CLOCKS_PER_SEC / 1000)))

static void logline(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    printf("[agent-init %6llu ms] ", (unsigned long long)ETICK());
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}

static int try_mount(const char *src, const char *dst)
{
    if (access(dst, F_OK) != 0) mkdir(dst, 0755);
    if (mount(src, dst, NULL, MS_BIND, NULL) == 0) { logline("mount %s -> %s ok", src, dst); return 0; }
    logline("mount %s -> %s skipped", src, dst);
    return -1;
}

/* 后端探测：--list-devices 在新版引擎里不稳定，直接用「跑一次真实推理」当判据，
 * 能出 token 才算后端就绪，CPU/GPU 都适用。 */
#include <dirent.h>
#include <ctype.h>

static const char *first_model(char *buf, size_t cap)
{
    DIR *d = opendir("/models");
    buf[0] = 0;
    if (!d) return NULL;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l > 5 && !strcmp(e->d_name + l - 5, ".gguf")) {
            snprintf(buf, cap, "/models/%s", e->d_name);
            break;
        }
    }
    closedir(d);
    return buf[0] ? buf : NULL;
}

static void sanitize(char *s)   /* 去掉 
 与转义序列，串口才好看 */
{
    char *w = s;
    for (char *r = s; *r; r++) {
        if (*r == '\r') continue;
        if (*r == 0x1b) { while (*r && *r != 'm') r++; continue; }
        *w++ = *r;
    }
    *w = 0;
}

static int probe_backends(char *summary, size_t cap)
{
    char model[320];
    if (!first_model(model, sizeof(model))) { snprintf(summary, cap, "no-model"); return 0; }
    eng_proc_t ep; char out[512] = {0};
    /* 真跑 2 个 token 才算后端就绪；pty 缺失时这里拿不到正文，会返回 0 字节 */
    int n = engine_ask(&ep, model, "hi", 2, 2, out, sizeof(out), 20000);
    for (char *p = out; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    if (n > 0) { snprintf(summary, cap, "CPU x2 · %s", out); return 1; }
    snprintf(summary, cap, "engine-fail n=%d exit=%d raw=%d", n, g_eng_status, g_eng_raw);
    FILE *df = fopen("/tmp/.eng", "r");
    char dl[256]; int dn = 0;
    while (df && fgets(dl, sizeof(dl), df) && dn < 12) {
        size_t l3 = strlen(dl);
        while (l3 && (dl[l3-1] == '\n' || dl[l3-1] == ' ')) dl[--l3] = 0;
        if (l3) { logline("  eng| %s", dl); dn++; }
    }
    if (df) fclose(df);
    return 0;
}

static void on_term(int sig) { (void)sig; logline("SIGTERM: 落盘并退出"); _exit(0); }

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    int is_pid1 = (getpid() == 1);

    /* PID1 不读 /etc/profile，环境变量必须在这里设给子进程继承 */
    setenv("LD_LIBRARY_PATH", "/opt/agentos/bin:/usr/lib/x86_64-linux-gnu", 0);
    setenv("GGML_BACKEND_PATH", "/opt/agentos/bin", 0);

    logline("start pid=%d %s", getpid(), is_pid1 ? "(PID1)" : "(测试模式)");
    if (is_pid1) {
        signal(SIGHUP, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        signal(SIGCHLD, SIG_DFL);   /* 不能忽略：pclose/waitpid 靠它回收子进程 */
        signal(SIGTERM, on_term);
        /* initramfs 启动时这些还没挂，PID1 负责挂 */
        mkdir("/dev", 0755); mkdir("/proc", 0755); mkdir("/sys", 0755);
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
        mount("proc", "/proc", "proc", 0, NULL);
        mount("sysfs", "/sys", "sysfs", 0, NULL);
        /* pty：引擎的 CLI 前端只往 /dev/tty 写，没有 devpts 连 forkpty 都失败 */
        mkdir("/dev/pts", 0755);
        if (mount("devpts", "/dev/pts", "devpts", 0, "newinstance,ptmxmode=0666,mode=0620") == 0)
            logline("devpts ok");
        else
            logline("devpts mount failed");
        try_mount("/dev/disk/by-label/DATA", "/var/agent");
        try_mount("/dev/disk/by-label/MODELS", "/models");
    }

    /* 字体与输入法表：按候选目录探测，缺哪个报哪个 */
    static const char *dirs[] = { SHARE, "font", "../font", "/opt/agentos/share", NULL };
    const char *res = NULL;
    for (int i = 0; dirs[i]; i++) {
        char probe[256];
        snprintf(probe, sizeof(probe), "%s/latin8x16.fnt", dirs[i]);
        if (access(probe, R_OK) == 0) { res = dirs[i]; break; }
    }
    if (!res) res = SHARE;
    char p1[256], p2[256], p3[256];
    snprintf(p1, sizeof(p1), "%s/latin8x16.fnt", res);
    snprintf(p2, sizeof(p2), "%s/cjk16.fnt", res);
    snprintf(p3, sizeof(p3), "%s/pinyin.tsv", res);
    logline("res dir = %s", res);
    font_t latin, cjk; ime_t ime;
    int have_font = (font_load(&latin, p1) == 0) && (font_load(&cjk, p2) == 0);
    int have_ime  = (ime_load(&ime, p3) > 0);
    logline("fonts %s (latin=%d cjk=%d) ime %s (%d 音节)",
            have_font ? "ok" : "missing",
            have_font ? (int)latin.count : 0, have_font ? (int)cjk.count : 0,
            have_ime ? "ok" : "missing", have_ime ? ime.ntab : 0);

    if (getenv("AGO_DEBUG")) {
        system("grep -m1 flags /proc/cpuinfo > /tmp/.ci 2>&1; /opt/agentos/bin/llama-cli --version >> /tmp/.ci 2>&1; echo rc=$? >> /tmp/.ci");
        FILE *cf = fopen("/tmp/.ci", "r");
        char cl[512]; int cn = 0;
        while (cf && fgets(cl, sizeof(cl), cf) && cn < 6) {
            cl[strcspn(cl, "\n")] = 0;
            logline("  cpu| %.180s", cl); cn++;
        }
        if (cf) fclose(cf);
    }

    /* 后端探测 */
    char backends[512];
    int nb = probe_backends(backends, sizeof(backends));
    logline("backends n=%d [%s]", nb, backends);


    /* 帧缓冲 */
    fb_t fb; int hw = 0;
    if (fb_open_dev(&fb, "/dev/fb0") == 0) { hw = 1; logline("fb0 %dx%d %dpp", fb.w, fb.h, fb.bpp); }
    else if (fb_open_mem(&fb, 1024, 640) == 0) logline("fb 降级为离屏 1024x640（串口模式）");
    else { logline("无可用显示，仅串口"); return 1; }

    text_t tx = { have_font ? &latin : NULL, have_font ? &cjk : NULL, C_TEXT };
    ui_state_t ui; ui_init(&ui);
    snprintf(ui.model, sizeof(ui.model), "未加载模型");
    snprintf(ui.backend, sizeof(ui.backend), "%s", nb ? backends : "-");
    ui_set_status(&ui, "%s", is_pid1 ? "PID1 · agent loop 就绪" : "测试模式");
    ui_hist_add(&ui, "AI> AgentOS 已启动。输入 /model 选择模型，或 /pull 下载。", C_TEXT);

    /* 真对话：把一轮问答跑出来并放进对话框，然后导出一帧 PNG 留证 */
    if (nb && getenv("AGO_FRAME")) {
        char model[320];
        if (first_model(model, sizeof(model))) {
            char Q[256] = "你好，用一句话介绍你自己";
            char A[4096] = {0};
            ui_hist_add(&ui, "你> 你好，用一句话介绍你自己", C_ACCENT);
            if (have_font) ui_render(&fb, &tx, &ui);
            eng_proc_t ep;
            long t0 = (long)ETICK();
            engine_ask(&ep, model, Q, 48, 4, A, sizeof(A), 120000);
            long dt = (long)ETICK() - t0;
            char line[5120];
            snprintf(line, sizeof(line), "AI> %s", A[0] ? A : "(引擎无输出)");
            ui_hist_add(&ui, line, C_TEXT);
            logline("chat done bytes=%zu dt=%ldms", strlen(A), dt);
            if (!A[0]) {   /* 没清洗出正文时，把原始输出抖出来看 */
                FILE *rf = fopen("/tmp/.eng", "r");
                char rl[200]; int rn = 0;
                while (rf && fgets(rl, sizeof(rl), rf) && rn < 6) { logline("  raw| %s", rl); rn++; }
                if (rf) fclose(rf);
            }
            if (have_font) { ui_render(&fb, &tx, &ui); }
            fb_write_ppm(&fb, "/tmp/agentos-frame.ppm", 1);
        }
    }
    if (have_font) ui_render(&fb, &tx, &ui);

    /* agent 主循环骨架：事件来自 stdin（串口/evdev），此处以心跳演示 */
    agent_t ag; memset(&ag, 0, sizeof(ag));
    ag.cap_mask = CAP_FS_R | CAP_FS_W | CAP_SPAWN | CAP_HALT;
    audit_init(&ag.audit);

    logline("enter agent loop");
    for (ag.step = 0; ag.step < 3; ag.step++) {
        char line[128];
        snprintf(line, sizeof(line), "EXEC 01 0 0 ;");
        op_rec_t op; char args[128]; char obs[512];
        int rc = op_parse(line, &op, args, sizeof(args));
        int v  = op_validate(&ag, &op);
        int d  = (rc == 0 && v == 0) ? op_dispatch(&ag, &op, args, obs, sizeof(obs)) : -1;
        uint32_t h = audit_append(&ag.audit, ag.step, line);
        logline("step %llu op=%s verdict=%d dispatch=%d audit=%08x obs=%s",
                (unsigned long long)ag.step, line, v, d, h, d >= 0 ? obs : "denied");
        if (have_font) {
            char h2[256];
            snprintf(h2, sizeof(h2), "◆ %s  dispatch=%d  audit=%08x", line, d, h);
            ui_hist_add(&ui, h2, C_WARN);
            ui_render(&fb, &tx, &ui);
        }
    }
    if (hw) logline("fb 已输出到 /dev/fb0");

    logline("idle（真实实现中此处阻塞在事件队列）");
    for (;;) pause();
    return 0;
}
