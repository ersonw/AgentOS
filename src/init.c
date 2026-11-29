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
#include <dirent.h>
#include <glob.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <linux/uinput.h>
#include <linux/input.h>
#include <sys/utsname.h>
#include "hw.h"
#include "input.h"

#define SHARE "/opt/agentos/share"
/* 墙钟毫秒：clock() 只算 CPU 时间，等引擎时几乎不动，measured 会谎报 1ms */
static uint64_t ETICK(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    static uint64_t base;              /* 用启动时刻做 0 点，日志更像人话 */
    if (!base) base = now;
    return now - base;
}

static void logline(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    printf("[agent-init %6llu ms] ", (unsigned long long)ETICK());
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}

/* 内核命令行也能带参数：AGO_FRAME=1 AGO_KEYS="nihao SP ENTER"
 * 这样服务器/虚拟机/无键盘机器都能被脚本化验证，不必依赖物理键盘。 */
static void env_from_cmdline(void)
{
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f) return;
    char buf[1024];
    if (!fgets(buf, sizeof(buf), f)) { fclose(f); return; }
    fclose(f);
    char *save = NULL;
    for (char *tk = strtok_r(buf, " \n", &save); tk; tk = strtok_r(NULL, " \n", &save)) {
        if (strncmp(tk, "AGO_", 4) != 0) continue;
        char *eq = strchr(tk, '=');
        if (!eq) continue;
        *eq = 0;
        if (!getenv(tk)) setenv(tk, eq + 1, 1);
    }
}


/* 循环回路上电：initramfs 里没人跑 systemd/networkd，lo 默认是 DOWN。
 * 引擎 bind 127.0.0.1 能成功（bind 不看 lo），但 PID1 用 connect() 探活会拿到
 * ENETUNREACH —— 表现就是"引擎 pid 一直存活、端口却在监听、客户端永远连不上"。
 * 不引 iproute2，直接 IOCTL 拉起 lo，真机上同样适用。 */
static int bring_up_lo(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);
    int r = -1;
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
        r = ioctl(fd, SIOCSIFFLAGS, &ifr);
    }
    close(fd);
    return r;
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
#include <glob.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <ctype.h>

static const char *first_model(char *buf, size_t cap)
{
    /* 真实机器上模型可能在：initramfs 内 /models、安装后的 /opt/agentos/models、
     * 或者 MODELS 分区挂载点。逐个试，全部落空才报缺模型——否则会把"目录没挂上"
     * 误判成"没模型"，UI 停在推理中而串口一片寂静（本轮踩的就是这个）。 */
    static const char *dirs[] = { "/models", "/opt/agentos/models", "/var/agent/models", "/" };
    buf[0] = 0;
    for (size_t i = 0; i < sizeof(dirs)/sizeof(dirs[0]); i++) {
        DIR *d = opendir(dirs[i]);
        if (!d) { logline("model dir %s 打不开（errno）", dirs[i]); continue; }
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l > 5 && !strcmp(e->d_name + l - 5, ".gguf")) {
                snprintf(buf, cap, "%s/%s", dirs[i], e->d_name);
                break;
            }
        }
        closedir(d);
        if (buf[0]) { logline("模型 = %s", buf); return buf; }
        logline("model dir %s 里没有 .gguf", dirs[i]);
    }
    return NULL;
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

/* GPU 后端"看得见但用不了"（驱动版本/架构不匹配）时，退回 CPU 基线再来一次。
 * 宁可慢，也不能开不了机 —— 这是"所有物理机都能跑"的兜底。 */
static int backend_fallback_cpu(eng_proc_t *ep)
{
    const char *bp = getenv("GGML_BACKEND_PATH");
    if (!bp || !strstr(bp, "/backends/") || strstr(bp, "/base")) return 0;
    char base[256];
    snprintf(base, sizeof(base), "%.*s/base", (int)(strstr(bp, "/backends/") - bp + 9), bp);
    if (access(base, R_OK) != 0) return 0;
    logline("GPU 后端不可用（%s）→ 回退 CPU 基线 %s", bp, base);
    setenv("GGML_BACKEND_PATH", base, 1);
    engine_reap(ep);
    memset(ep, 0, sizeof(*ep));
    ep->master = -1;
    return 1;
}

static int probe_backends(char *summary, size_t cap)
{
    char model[320];
    if (!first_model(model, sizeof(model))) { snprintf(summary, cap, "no-model"); return 0; }
    eng_proc_t ep; char out[512] = {0};
    /* 健康检查只跑 1 个 token：这不是性能测试，是要证明后端真的能出词。
     * 8 个 token 在 TCG 虚拟机里要等好几分钟，没必要。 */
    if (getenv("AGO_SKIP_PROBE")) { snprintf(summary, cap, "probe-skipped"); return 1; }
    logline("probe engine (1 token)…");
    int n = engine_ask(&ep, model, "hi", 1, 4, out, sizeof(out), 600000);
    logline("probe done n=%d", n);
    if (n <= 0 && backend_fallback_cpu(&ep)) {
        logline("retry with CPU baseline…");
        n = engine_ask(&ep, model, "hi", 1, 4, out, sizeof(out), 600000);
        logline("probe retry n=%d", n);
    }
    int nthr = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (nthr < 1) nthr = 1;
    for (char *p = out; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    if (n > 0) { snprintf(summary, cap, "CPU x%d - ready", nthr); return 1; }
    snprintf(summary, cap, "engine-fail n=%d exit=%d raw=%d %.160s", n, g_eng_status, g_eng_raw, out);
    {   /* 引擎起不来时把服务端日志抖到串口，否则只能瞎猜 */
        FILE *sf = fopen("/tmp/.srv.log", "r");
        char sl[200]; int sn = 0;
        while (sf && fgets(sl, sizeof(sl), sf)) { logline("  srv| %s", sl); if (++sn > 12) break; }
        if (sf) fclose(sf);
        logline("  srv| (end, %d 行)", sn);
    }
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

/* 后端目录里真的有可加载的库才算数（防止路径存在但库没打进去） */
/* 键盘/显示相关的驱动在 Debian 内核里大半是模块（=m），必须按依赖顺序 insmod：
 * usb-common → usbcore → xhci_hcd → xhci_pci → hid → usbhid；evdev 单独一个。
 * PS/2（i8042 + atkbd）和 VESA framebuffer 是内建的，不需要模块。 */

/* 用内核 uinput 造一块虚拟键盘，把键真正"按"下去。
 * 用途：在虚拟机/无物理键盘的机器上验证 evdev→键码→输入法 整条链路，
 * 事件是内核投递的，不是程序里直接改 UI 状态。 */
/* 在新设备出现在 /dev/input 后，按名字找到它的 event 结点 */
static const char *find_input_by_name(const char *want)
{
    static char path[64];
    glob_t g;
    if (glob("/dev/input/event*", 0, NULL, &g) != 0) return NULL;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        int fd = open(g.gl_pathv[i], O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        char name[80] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        close(fd);
        if (strstr(name, want)) { snprintf(path, sizeof(path), "%s", g.gl_pathv[i]); globfree(&g); return path; }
    }
    globfree(&g);
    return NULL;
}

static int vkbd_dev_open(void)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) { logline("vkbd: /dev/uinput 打不开 errno=%d", errno); return -1; }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    /* 必须把用到的键码都声明上：字母键码不连续（n=49 就不在 1..32 里），
     * 没声明的事件会被 uinput 直接丢掉 */
    for (int k = 1; k <= 255; k++) ioctl(fd, UI_SET_KEYBIT, k);

    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    us.id.bustype = BUS_USB;
    us.id.vendor = 0x1209; us.id.product = 0x0001;
    snprintf(us.name, sizeof(us.name), "AgentOS Virtual Keyboard");
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        logline("vkbd: 创建设备失败 errno=%d", errno); close(fd); return -1;
    }
    /* 等结点出现在 /dev/input（devtmpfs 是异步建节点的） */
    for (int i = 0; i < 40 && !find_input_by_name("AgentOS Virtual Keyboard"); i++) usleep(50000);
    return fd;
}

/* 逐个键码按下+抬起，中间带 SYN，和真键盘产生的序列一致 */
static void vkbd_emit(int fd, const char *spec)
{
    char buf[512]; snprintf(buf, sizeof(buf), "%s", spec);
    char *save = NULL;
    for (char *tk = strtok_r(buf, " ,", &save); tk; tk = strtok_r(NULL, " ,", &save)) {
        int codes[32]; int nc = 0;
        if (!strcmp(tk, "spc")) codes[nc++] = KEY_SPACE;
        else if (!strcmp(tk, "enter")) codes[nc++] = KEY_ENTER;
        else if (!strcmp(tk, "bs")) codes[nc++] = KEY_BACKSPACE;
        else {                                  /* 连续字母按"一次一键"拆开 */
            for (const char *c = tk; *c && nc < 32; c++) {
                int k = input_char_key(*c);
                if (k) codes[nc++] = k;
            }
        }
        for (int ci = 0; ci < nc; ci++) {
        int code = codes[ci];
        if (!code) continue;
        struct input_event ev[4];
        memset(ev, 0, sizeof(ev));
        ev[0].type = EV_KEY; ev[0].code = code; ev[0].value = 1;
        ev[1].type = EV_SYN; ev[1].code = SYN_REPORT; ev[1].value = 0;
        ev[2].type = EV_KEY; ev[2].code = code; ev[2].value = 0;
        ev[3].type = EV_SYN; ev[3].code = SYN_REPORT; ev[3].value = 0;
        write(fd, ev, sizeof(ev));
        usleep(30000);
        }
    }
    logline("vkbd: 已注入 %s", spec);
}

static void load_kernel_modules(void)
{
    struct utsname u;
    if (uname(&u) != 0) return;
    static const struct { const char *file, *name; } mods[] = {
        { "drivers/usb/common/usb-common.ko",   "usb_common" },
        { "drivers/usb/core/usbcore.ko",      "usbcore" },
        { "drivers/usb/host/xhci-hcd.ko",     "xhci_hcd" },
        { "drivers/usb/host/xhci-pci.ko",     "xhci_pci" },
        { "drivers/hid/hid.ko",               "hid" },
        { "drivers/hid/usbhid/usbhid.ko",     "usbhid" },
        { "drivers/input/evdev.ko",           "evdev" },
        { "drivers/input/misc/uinput.ko",     "uinput" },
        { NULL, NULL }
    };
    int ok = 0, total = 0;
    for (int i = 0; mods[i].file; i++) {
        char path[256];
        snprintf(path, sizeof(path), "/lib/modules/%s/kernel/%s", u.release, mods[i].file);
        if (access(path, R_OK) != 0) continue;
        total++;
        char sysp[96];
        snprintf(sysp, sizeof(sysp), "/sys/module/%s", mods[i].name);
        if (access(sysp, F_OK) == 0) { ok++; continue; }        /* 已是内建或已加载 */
        char cmd[400];
        snprintf(cmd, sizeof(cmd), "insmod %s > /tmp/.mod 2>&1", path);
        system(cmd);
        if (access(sysp, F_OK) == 0) {
            ok++;
            logline("module %s ok", mods[i].name);
        } else {
            FILE *mf = fopen("/tmp/.mod", "r");
            char ml[200] = "?";
            if (mf) { if (!fgets(ml, sizeof(ml), mf)) ml[0] = 0; fclose(mf); }
            logline("module %s FAILED: %s", mods[i].name, ml);
            unlink("/tmp/.mod");
        }
    }
    if (total) logline("modules %d/%d loaded", ok, total);
    else       logline("modules none in image（PS/2 & VESA 仍可用）");
}

static int dir_lib_count(const char *d)
{
    DIR *dp = opendir(d);
    if (!dp) return 0;
    struct dirent *e; int n = 0;
    while ((e = readdir(dp))) {
        if (!strncmp(e->d_name, "lib", 3) && strstr(e->d_name, ".so")) n++;
    }
    closedir(dp);
    return n;
}

/* 把一段 UTF-8（一个候选词或一个字符）拼进输入行 */
static void push_utf8(ui_state_t *s, const char *u)
{
    size_t l = strlen(s->input), add = strlen(u);
    if (l + add >= sizeof(s->input)) return;
    memcpy(s->input + l, u, add + 1);
}

static void eng_log_bridge(const char *m) { logline("[engine] %s", m); }

static eng_proc_t g_ep;          /* 引擎进程只拉起一次，之后每轮复用 */
static int        g_ep_ready = 0;

/* 把输入行交给引擎，回答写进历史区 */
static void submit_turn(ui_state_t *s, fb_t *fb, text_t *tx, int have_font)
{
    if (!s->input[0]) return;
    char q[256];
    snprintf(q, sizeof(q), "%s", s->input);
    char hdr[300];
    snprintf(hdr, sizeof(hdr), "你> %s", q);
    ui_hist_add(s, hdr, C_ACCENT);
    s->input[0] = 0;
    s->pinyin[0] = 0;
    s->ncand = 0;
    s->busy = 1;
    ui_set_status(s, "推理中…");
    if (have_font) ui_render(fb, tx, s);

    char model[320];
    if (!first_model(model, sizeof(model))) {
        ui_hist_add(s, "AI> 未找到 GGUF 模型（/models 下放 *.gguf 即可）", C_WARN);
        s->busy = 0; ui_set_status(s, "缺模型");
        if (have_font) ui_render(fb, tx, s);
        return;
    }

    logline("submit_turn enter model=%s", model);
    engine_set_logger(eng_log_bridge);   /* 引擎日志并进串口，真机上唯一可见窗口 */
    long wait_ms = 120000;
    const char *w = getenv("AGO_ENGINE_WAIT");
    if (w) wait_ms = atol(w);
    /* 线程数按真实核数走：真机上 4 线程硬编码在 2 核机器上就是自伤 */
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > 8) ncpu = 8;   /* 0.5B 模型用不到更多线程，超过只会抢核 */
    int threads = (int)ncpu;
    logline("engine_start 调用（wait=%ld ms, threads=%d）", wait_ms, threads);
    if (!g_ep_ready && engine_start(&g_ep, model, threads, wait_ms) != 0) {
        /* 失败必须上串口：只写进 /tmp/.srv.log 的话，真机上根本看不到 */
        logline("engine start FAILED status=%d（详见 /tmp/.srv.log、/tmp/.exec_err）", engine_reap(&g_ep));
        { FILE *sf = fopen("/tmp/.srv.log", "r");
          if (sf) { char fl[512]; size_t n = fread(fl, 1, sizeof(fl) - 1, sf); fl[n] = 0;
                    for (char *q = fl; *q; q++) if (*q == '\n') *q = ' ';
                    logline("  srv.log: %.400s", fl); fclose(sf); } }
        ui_hist_add(s, "AI> 引擎启动失败（看 /tmp/.srv.log）", C_WARN);
        s->busy = 0; ui_set_status(s, "引擎失败");
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    { static int logged = 0;
      if (!logged) {
        logged = 1;
        const char *pe = getenv("AGO_ENGINE_PORT");
        int pn = pe ? atoi(pe) : 18765;
        logline("engine ready pid=%d port=%d backend=%s", g_ep.pid, pn,
                getenv("GGML_BACKEND_PATH") ? getenv("GGML_BACKEND_PATH") : "-");
      } }
    g_ep_ready = 1;

    enum { ACAP = 4096 };
    char *A = calloc(1, ACAP);
    if (!A) { s->busy = 0; return; }
    long t0 = (long)ETICK();
    engine_ask(&g_ep, model, q, 96, 4, A, ACAP, wait_ms);
    logline("ask q=\"%s\" wait=%ldms", q, wait_ms);
    long dt = (long)ETICK() - t0;
    logline("chat done bytes=%zu dt=%ldms text=%.60s", strlen(A), dt, A);

    /* 历史行有长度上限，长回答按句子切块，别让 UI 截掉后半段 */
    if (A[0]) {
        char chunk[220]; size_t cl = 0; int first = 1;
        for (const char *p = A; *p; p++) {
            size_t need = 1;
            if ((unsigned char)*p >= 0xE0) need = 3;
            else if ((unsigned char)*p >= 0xC0) need = 2;
            if (cl + need + 8 >= sizeof(chunk) || *p == '\n') {
                chunk[cl] = 0;
                char line[240];
                snprintf(line, sizeof(line), "%s%s", first ? "AI> " : "    ", chunk);
                if (chunk[0]) ui_hist_add(s, line, C_TEXT);
                first = 0; cl = 0;
                if (*p == '\n') continue;
            }
            memcpy(chunk + cl, p, need); cl += need; p += need - 1;
        }
        chunk[cl] = 0;
        if (cl) {
            char line[240];
            snprintf(line, sizeof(line), "%s%s", first ? "AI> " : "    ", chunk);
            ui_hist_add(s, line, C_TEXT);
        }
    } else {
        ui_hist_add(s, "AI> (引擎无输出)", C_WARN);
    }
    free(A);
    s->busy = 0;
    ui_set_status(s, "就绪 - %ld ms", dt);
    if (have_font) ui_render(fb, tx, s);
}

static void ime_sync(ui_state_t *s, ime_t *im);

/* 一个按键的完整处理：IME 组合、退格、候选上屏、回车提交。
 * 键盘事件和脚本回放（AGO_KEYS）都走这里，路径只有一条。 */
static void key_dispatch(int code, ui_state_t *s, ime_t *im, fb_t *fb, text_t *tx,
                         int have_font, int have_ime, int *ascii_mode)
{
    if (code == KEY_ENTER || code == KEY_KPENTER) {
        logline("ENTER input=\"%s\" pinyin=\"%s\"", s->input, s->pinyin);
        submit_turn(s, fb, tx, have_font);
        return;
    }
    if (code == KEY_BACKSPACE) {
        if (s->pinyin[0]) { ime_backspace(im); ime_sync(s, im); }
        else {
            size_t l = strlen(s->input);
            /* UTF-8 往回退一个完整字符，别把中文退成半截 */
            while (l && ((unsigned char)s->input[l-1] & 0xC0) == 0x80) l--;
            if (l) s->input[l-1] = 0;
        }
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    if (code == KEY_ESC) {                       /* ESC = 中/英 模式切换 */
        *ascii_mode = !*ascii_mode;
        s->pinyin[0] = 0; s->ncand = 0;
        ime_reset(im);
        ui_set_status(s, *ascii_mode ? "英文模式（ESC 切回中文）" : "中文模式");
        logline("input mode -> %s", *ascii_mode ? "ASCII" : "IME");
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    /* 数字键选候选（1..9），没有候选时当普通字符 */
    if (code >= KEY_1 && code <= KEY_9 && s->ncand) {
        const char *r = ime_pick(im, code - KEY_1);
        if (r) push_utf8(s, r);
        ime_sync(s, im);
        if (have_font) ui_render(fb, tx, s);
        return;
    }
    unsigned char ch = input_key_char(code);
    if (!ch) return;
    if (ch >= 'a' && ch <= 'z' && have_ime && !*ascii_mode) {
        ime_feed(im, (char)ch);
        ime_sync(s, im);
    } else if (ch == ' ') {
        if (s->ncand) {                           /* 有候选：空格上屏首选 */
            const char *r = ime_top(im);
            if (r) push_utf8(s, r);
            ime_sync(s, im);
        } else if (s->pinyin[0]) {
            /* 没有候选：把原始字母当英文上屏（标准输入法行为），
             * 否则这个对话框里根本打不出英文 */
            push_utf8(s, s->pinyin);
            s->pinyin[0] = 0;
            ime_reset(im);
            ime_sync(s, im);
            push_utf8(s, " ");
        } else {
            push_utf8(s, " ");
        }
    } else {
        char one[2] = { (char)ch, 0 };
        push_utf8(s, one);
    }
    if (have_font) ui_render(fb, tx, s);
}

/* 输入法状态同步到 UI（候选条要跟键盘一致） */
static void ime_sync(ui_state_t *s, ime_t *im)
{
    snprintf(s->pinyin, sizeof(s->pinyin), "%s", im->buf);
    s->ncand = im->ncand;
    s->sel = im->sel;
    for (int i = 0; i < im->ncand && i < 9; i++)
        snprintf(s->cand[i], sizeof(s->cand[i]), "%s", im->cand[i]);
}

static void on_term(int sig) { (void)sig; logline("SIGTERM: 落盘并退出"); _exit(0); }

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    env_from_cmdline();
    int is_pid1 = (getpid() == 1);
    { FILE *cf = fopen("/proc/cmdline", "r"); char cb[512] = "?"; size_t n = 0;
      if (cf) { n = fread(cb, 1, sizeof(cb)-1, cf); cb[n] = 0; fclose(cf); }
      logline("cmdline=%.300s", cb); }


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
        logline("lo 上电 %s", bring_up_lo() == 0 ? "ok" : "失败");
        /* AGO_SHELL=1：fork 一个子 shell 挂到 /dev/ttyS1（QEMU -serial pty 接宿主 pty）。
         * 早先的版本直接把 PID1 exec 成 sh，导致 PID1 自己的串口日志全丢——所以改成子进程，
         * 主机日志照旧走 ttyS0，同时留一条可交互通道做 guest 内取证。 */
        if (getenv("AGO_SHELL")) {
            pid_t sh = fork();
            if (sh == 0) {
                setsid();
                int c = open("/dev/ttyS1", O_RDWR);
                if (c >= 0) { dup2(c, 0); dup2(c, 1); dup2(c, 2); close(c); }
                execl("/bin/sh", "sh", "-i", (char *)NULL);
                _exit(127);
            }
            logline("AGO_SHELL: 子 shell pid=%d 挂在 /dev/ttyS1", (int)sh);
        }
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
    {   /* 状态栏显示模型文件名，不带路径 */
        char mb[320] = "未加载模型";
        if (first_model(mb, sizeof(mb))) {
            const char *b = strrchr(mb, '/'); b = b ? b + 1 : mb;
            snprintf(ui.model, sizeof(ui.model), "%s", b);
        } else snprintf(ui.model, sizeof(ui.model), "%s", mb);
    }
    snprintf(ui.backend, sizeof(ui.backend), "%s", nb ? backends : "-");
    ui_set_status(&ui, "%s", is_pid1 ? "PID1 - agent loop 就绪" : "测试模式");
    ui_hist_add(&ui, "AI> AgentOS 已启动。输入 /model 选择模型，或 /pull 下载。", C_TEXT);

    /* 真对话：把一轮问答跑出来并放进对话框，然后导出一帧 PNG 留证 */
    if (nb && getenv("AGO_FRAME") && strcmp(getenv("AGO_FRAME"), "0")) {
        char model[320];
        if (first_model(model, sizeof(model))) {
            char Q[256] = "你好，用一句话介绍你自己";
            char A[4096] = {0};
            ui_hist_add(&ui, "你> 你好，用一句话介绍你自己", C_ACCENT);
            if (have_font) ui_render(&fb, &tx, &ui);
            eng_proc_t ep;
            long t0 = (long)ETICK();
            /* 慢机器（TCG/老 CPU）出 48 token 是分钟级，超时上限必须可调 */
            { long aw = getenv("AGO_ASK_WAIT") ? atol(getenv("AGO_ASK_WAIT")) : 240000;
              engine_ask(&ep, model, Q, 48, 4, A, sizeof(A), aw); }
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

    /* ---- 硬件自适配：不猜，读机器上真实存在的 CPU 特性与显卡节点 ---- */
    char bdir[256], bwhy[32], cpu[96];
    hw_pick_backend(bdir, sizeof(bdir), bwhy, sizeof(bwhy));
    hw_cpu_name(cpu, sizeof(cpu));
    static const char *gname[] = { "无独显", "NVIDIA", "AMD", "Intel", "DRM/未识别" };
    int nlib = dir_lib_count(bdir);
    logline("hw cpu=\"%s\" tier=%d gpu=%s(%d) backend=%s libs=%d (%s)",
            cpu, hw_cpu_tier(), gname[hw_gpu_kind()], hw_gpu_kind(), bdir, nlib, bwhy);
    /* 显式指定优先：调试/取证时可以用 AGO_BACKEND 或 GGML_BACKEND_PATH 覆盖探测结果 */
    if (getenv("GGML_BACKEND_PATH") && strcmp(getenv("GGML_BACKEND_PATH"), "/opt/agentos/bin")) {
        logline("后端由环境变量指定：%s（跳过探测结果 %s）", getenv("GGML_BACKEND_PATH"), bdir);
    } else if (nlib >= 2) {          /* 库不全就别改路径，免得把能跑的环境弄坏 */
        setenv("GGML_BACKEND_PATH", bdir, 1);
        /* 后端库可能在别的目录，动态链接器要能找到它 */
        char lp[512];
        snprintf(lp, sizeof(lp), "%s:/opt/agentos/bin:/usr/lib/x86_64-linux-gnu", bdir);
        setenv("LD_LIBRARY_PATH", lp, 1);
        logline("GGML_BACKEND_PATH=%s", bdir);
    }

    load_kernel_modules();

    /* 验证用：先造虚拟键盘并按键，事件由内核投递给 evdev */
    const char *vk = getenv("AGO_VKBD");
    int vkfd = -1;
    if (vk && *vk) {
        vkfd = vkbd_dev_open();
        const char *node = find_input_by_name("AgentOS Virtual Keyboard");
        if (vkfd >= 0 && node) { logline("vkbd node=%s", node); setenv("AGO_KBD", node, 1); }
    }

    kbd_t kb;
    int have_kbd = (input_open_kbd(&kb, getenv("AGO_KBD")) == 0);
    if (vkfd >= 0 && have_kbd) vkbd_emit(vkfd, vk);   /* 设备已打开，事件进队列 */
    if (have_kbd) logline("kbd ok [%s] %s", kb.name, kb.path);
    else          logline("kbd none（无 /dev/input 或无键盘：退化为演示/串口模式）");

    int ascii_mode = 0;              /* 0=中文（拼音）1=英文直打 */

    /* agent 审计骨架先跑一轮，确认能力位与哈希链在这台机器上正常 */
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
            snprintf(h2, sizeof(h2), "* %s  dispatch=%d  audit=%08x", line, d, h);
            ui_hist_add(&ui, h2, C_WARN);
            ui_render(&fb, &tx, &ui);
        }
    }
    if (hw) logline("fb 已输出到 /dev/fb0");

    /* ---- 无键盘环境（服务器/CI/串口机）的确定性回放：
     * AGO_KEYS="ni SP hao SP ENTER" 逐个喂进同一条处理链，
     * 让输入法→提交→引擎→渲染 这条链路在没有物理键盘时也能被验证 ---- */
    const char *keys = getenv("AGO_KEYS");
    if (keys && have_font) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s", keys);
        for (char *c = buf; *c; c++) if (*c == ',') *c = ' ';   /* 内核命令行里用逗号分隔 */
        char *save = NULL;
        for (char *tk = strtok_r(buf, " ,", &save); tk; tk = strtok_r(NULL, " ,", &save)) {
            int code = 0;
            if (!strcmp(tk, "ENTER"))      code = KEY_ENTER;
            else if (!strcmp(tk, "BS"))    code = KEY_BACKSPACE;
            else if (!strcmp(tk, "ESC"))   code = KEY_ESC;
            else if (!strcmp(tk, "SP"))    code = KEY_SPACE;
            else if (tk[0] >= 'a' && tk[0] <= 'z' && !tk[1]) code = KEY_A + (tk[0] - 'a');
            else if (tk[0] == '0' && !tk[1]) code = KEY_0;
            else if (tk[0] >= '1' && tk[0] <= '9' && !tk[1]) code = KEY_1 + (tk[0] - '1');
            if (!code && tk[0] >= 'a' && tk[0] <= 'z') {
                /* 连续字母（如 nihao）按一次一键拆开喂，模拟真实打字 */
                for (const char *c = tk; *c; c++) {
                    key_dispatch(input_char_key(*c), &ui, &ime, &fb, &tx, have_font, have_ime, &ascii_mode);
                    usleep(20000);
                }
                continue;
            }
            if (!code) continue;
            key_dispatch(code, &ui, &ime, &fb, &tx, have_font, have_ime, &ascii_mode);
            usleep(20000);
        }
        fb_write_ppm(&fb, "/tmp/agentos-frame.ppm", 1);
        logline("keys replay done hist=%d", ui.hist.n);
    }

    /* ---- 真·对话框事件循环：键盘 → 输入法 → 引擎 → 渲染 ---- */
    if (have_kbd && have_font) {
        ui_set_status(&ui, "就绪 - 回车发送 %s", bwhy);
        ui_render(&fb, &tx, &ui);
        logline("interactive ready（键盘 %s）", kb.name);
        for (;;) {
            int code = input_poll_key(&kb);
            if (!code) { usleep(3000); continue; }
            if (getenv("AGO_KBD_DEBUG")) logline("key code=%d ascii=%d pinyin=\"%s\"",
                                                 code, (int)input_key_char(code), ui.pinyin);
            key_dispatch(code, &ui, &ime, &fb, &tx, have_font, have_ime, &ascii_mode);
        }
    }

    logline("idle（无键盘输入源，主循环空转等信号）");
    if (!is_pid1) return 0;          /* 测试模式下跑完演示就退出，别吊着 */
    for (;;) pause();
    return 0;
}
