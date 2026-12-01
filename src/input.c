/* input.c — USB/PS2 键盘接入（走 Linux 的 evdev）
 *
 * 不需要自己写 USB 协议：Linux 内核已有 xhci/uhci + usbhid，键盘表现为
 * /dev/input/eventN。这里只做两件事：找到「有 A~Z 和回车」的那个设备，
 * 再把 struct input_event 里的键码排队成字符。
 */
#include "input.h"
#include "agentos.h"

#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <glob.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/input.h>

static int has_key(int fd, int code)
{
    unsigned char bits[(KEY_MAX + 7) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) < 0) return 0;
    return (bits[code / 8] >> (code % 8)) & 1;
}

static int is_keyboard(int fd)
{
    /* 真键盘至少要有字母、回车、空格；鼠标/电源键/触摸屏都过不了这一关 */
    return has_key(fd, KEY_A) && has_key(fd, KEY_ENTER) && has_key(fd, KEY_SPACE);
}

static int path_busy(kbd_t *arr, int count, const char *path)
{
    for (int i = 0; i < count; i++) if (!strcmp(arr[i].path, path)) return 1;
    return 0;
}

/* 打开一个 event 结点；成功返回 0 并把 fd/name/path 写进 kb */
static int kbd_try_open(kbd_t *kb, const char *path, int quiet)
{
    memset(kb, 0, sizeof(*kb));
    kb->fd = -1;
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) { if (!quiet) logline("input: %s 打不开 errno=%d", path, errno); return -1; }
    char name[80] = "?";
    ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
    if (!is_keyboard(fd)) {
        if (!quiet) logline("input: %s [%s] 不是键盘（缺 A/ENTER/SPACE），跳过", path, name);
        close(fd);
        return -1;
    }
    kb->fd = fd;
    snprintf(kb->name, sizeof(kb->name), "%s", name);
    snprintf(kb->path, sizeof(kb->path), "%s", path);
    return 0;
}

int input_bind_keyboards(kbd_t *arr, int max, const char *force_path)
{
    for (int i = 0; i < max; i++) { memset(&arr[i], 0, sizeof(arr[i])); arr[i].fd = -1; }

    if (force_path) {
        if (kbd_try_open(&arr[0], force_path, 0) == 0) {
            logline("kbd[0] ok [%s] %s", arr[0].name, arr[0].path);
            return 1;
        }
        return 0;
    }

    glob_t g;
    int count = 0;
    if (glob("/dev/input/event*", 0, NULL, &g) != 0) return 0;
    /* glob 是按字典序的：event10 会排在 event2 前面，但我们要的是"能用的都打开"，
     * 顺序只影响日志可读性，不影响功能 */
    for (size_t i = 0; i < g.gl_pathc && count < max; i++) {
        if (kbd_try_open(&arr[count], g.gl_pathv[i], 0) == 0) {
            logline("kbd[%d] ok [%s] %s", count, arr[count].name, arr[count].path);
            count++;
        }
    }
    globfree(&g);
    return count;
}

int input_rescan_keyboards(kbd_t *arr, int *count, int max)
{
    if (*count >= max) return 0;
    glob_t g;
    int added = 0;
    if (glob("/dev/input/event*", 0, NULL, &g) != 0) return 0;
    for (size_t i = 0; i < g.gl_pathc && *count < max; i++) {
        const char *p = g.gl_pathv[i];
        if (path_busy(arr, *count, p)) continue;      /* 已打开（含鼠标等已跳过的，不算） */
        /* 只处理"新出现"的结点：已跳过的鼠标结点不存在 busy 记录，会每轮重试一次，
         * 代价是一次 open+ioctl，2s 一次，可以接受 */
        if (kbd_try_open(&arr[*count], p, 1) == 0) {
            logline("kbd[%d] 热插拔接入 [%s] %s", *count, arr[*count].name, arr[*count].path);
            (*count)++; added++;
        }
    }
    globfree(&g);
    return added;
}

void input_log_devices(void)
{
    glob_t g;
    if (glob("/dev/input/event*", 0, NULL, &g) != 0) { logline("input: 没有任何 event 结点"); return; }
    for (size_t i = 0; i < g.gl_pathc; i++) {
        int fd = open(g.gl_pathv[i], O_RDONLY | O_NONBLOCK);
        if (fd < 0) { logline("input: %s open 失败 errno=%d", g.gl_pathv[i], errno); continue; }
        char name[80] = "?";
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        logline("input: %s [%s] %s", g.gl_pathv[i], name, is_keyboard(fd) ? "keyboard" : "not-keyboard");
        close(fd);
    }
    globfree(&g);
}

/* 读一个按键（只取按下事件）；返回 0 = 本次没有，>0 = KEY_* 码
 * 一次 read 通常拿到多个键（快速输入/按住连发），必须排队按原顺序逐个返回，
 * 只取最后一个会丢键，后进先出会打乱输入顺序（两种错都真踩过） */
int input_poll_key(kbd_t *kb)
{
    if (kb->fd < 0) return 0;
    if (kb->npend == 0) {
        struct input_event ev[16];
        ssize_t r = read(kb->fd, ev, sizeof(ev));
        if (r > 0) {
            for (size_t i = 0; i < (size_t)r / sizeof(ev[0]); i++) {
                if (ev[i].type != EV_KEY) continue;
                /* 第六十轮：Shift 是状态键。原来只收 value==1 的按下键、把 Shift 当普通键丢掉，
                 * 结果真机上永远打不出大写和 !@# 这些符号 —— 一路按下去全是小写。
                 * 这里把按下/松开（含自动重复 value==2）都用来维护状态，并给每个键记住按下瞬间的 Shift。 */
                if (ev[i].code == KEY_LEFTSHIFT || ev[i].code == KEY_RIGHTSHIFT) {
                    kb->shift = ev[i].value ? 1 : 0;
                    continue;
                }
                /* 第六十五轮：Ctrl / Alt 也是状态键，必须和 Shift 一样"只维护状态、不排队"，
                 * 否则 Ctrl+C 会被当成字母 c（Ctrl 自己还会被丢掉），修饰键永远不生效。 */
                if (ev[i].code == KEY_LEFTCTRL || ev[i].code == KEY_RIGHTCTRL) {
                    kb->ctrl = ev[i].value ? 1 : 0;
                    continue;
                }
                if (ev[i].code == KEY_LEFTALT || ev[i].code == KEY_RIGHTALT) {
                    kb->alt = ev[i].value ? 1 : 0;
                    continue;
                }
                if (ev[i].value == 1 && kb->npend < 64) {
                    kb->pend[kb->npend] = ev[i].code;
                    kb->pshift[kb->npend] = kb->shift;
                    kb->pctrl[kb->npend] = kb->ctrl;
                    kb->palt[kb->npend] = kb->alt;
                    kb->npend++;
                }
            }
        }
    }
    if (kb->npend == 0) return 0;
    int v = kb->pend[0];
    kb->last_shift = kb->pshift[0];
    kb->last_ctrl = kb->pctrl[0];
    kb->last_alt = kb->palt[0];
    for (int i = 1; i < kb->npend; i++) {
        kb->pend[i-1] = kb->pend[i];
        kb->pshift[i-1] = kb->pshift[i];
        kb->pctrl[i-1] = kb->pctrl[i];
        kb->palt[i-1] = kb->palt[i];
    }
    kb->npend--;
    return v;
}

/* ================= 鼠标 / 触摸 ================= */

static int has_rel(int fd, int code)
{
    unsigned char bits[(REL_MAX + 7) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(bits)), bits) < 0) return 0;
    return (bits[code / 8] >> (code % 8)) & 1;
}

static int has_abs(int fd, int code)
{
    unsigned char bits[(ABS_MAX + 7) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(bits)), bits) < 0) return 0;
    return (bits[code / 8] >> (code % 8)) & 1;
}

/* 是真鼠标：要么有相对 X/Y 且能按键，要么有绝对 X/Y（触摸屏/数位板） */
static int is_mouse(int fd)
{
    if (is_keyboard(fd)) return 0;                 /* 键盘不抢 */
    if (has_rel(fd, REL_X) && has_rel(fd, REL_Y)) return 1;
    if (has_abs(fd, ABS_X) && has_abs(fd, ABS_Y) && has_key(fd, BTN_LEFT)) return 1;
    if (has_abs(fd, ABS_MT_POSITION_X) && has_abs(fd, ABS_MT_POSITION_Y)) return 1;
    return 0;
}

static int mouse_try_open(mouse_t *m, const char *path, int quiet)
{
    memset(m, 0, sizeof(*m));
    m->fd = -1;
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) { if (!quiet) logline("mouse: %s 打不开 errno=%d", path, errno); return -1; }
    char name[80] = "?";
    ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
    if (!is_mouse(fd)) {
        if (!quiet) logline("mouse: %s [%s] 不是鼠标（无 REL_X/Y 也无 ABS_X/Y），跳过", path, name);
        close(fd);
        return -1;
    }
    m->fd = fd;
    m->isabs = has_abs(fd, ABS_X) || has_abs(fd, ABS_MT_POSITION_X);
    if (m->isabs) {
        struct input_absinfo ai;
        int ax = has_abs(fd, ABS_X) ? ABS_X : ABS_MT_POSITION_X;
        int ay = has_abs(fd, ABS_Y) ? ABS_Y : ABS_MT_POSITION_Y;
        m->minx = m->miny = 0; m->maxx = m->maxy = 32767;
        if (ioctl(fd, EVIOCGABS(ax), &ai) == 0) { m->minx = ai.minimum; m->maxx = ai.maximum; }
        if (ioctl(fd, EVIOCGABS(ay), &ai) == 0) { m->miny = ai.minimum; m->maxy = ai.maximum; }
    }
    snprintf(m->name, sizeof(m->name), "%s", name);
    snprintf(m->path, sizeof(m->path), "%s", path);
    return 0;
}

static int mpath_busy(mouse_t *arr, int count, const char *path)
{
    for (int i = 0; i < count; i++) if (!strcmp(arr[i].path, path)) return 1;
    return 0;
}

int input_bind_mice(mouse_t *arr, int max)
{
    for (int i = 0; i < max; i++) { memset(&arr[i], 0, sizeof(arr[i])); arr[i].fd = -1; }
    glob_t g;
    int count = 0;
    if (glob("/dev/input/event*", 0, NULL, &g) != 0) return 0;
    for (size_t i = 0; i < g.gl_pathc && count < max; i++) {
        if (mouse_try_open(&arr[count], g.gl_pathv[i], 0) == 0) {
            logline("mouse[%d] ok [%s] %s %s range=%d..%d/%d..%d", count, arr[count].name,
                    arr[count].path, arr[count].isabs ? "绝对" : "相对",
                    arr[count].minx, arr[count].maxx, arr[count].miny, arr[count].maxy);
            count++;
        }
    }
    globfree(&g);
    return count;
}

int input_rescan_mice(mouse_t *arr, int *count, int max)
{
    if (*count >= max) return 0;
    glob_t g;
    int added = 0;
    if (glob("/dev/input/event*", 0, NULL, &g) != 0) return 0;
    for (size_t i = 0; i < g.gl_pathc && *count < max; i++) {
        const char *p = g.gl_pathv[i];
        if (mpath_busy(arr, *count, p)) continue;
        if (mouse_try_open(&arr[*count], p, 1) == 0) {
            logline("mouse[%d] 热插拔接入 [%s] %s %s", *count, arr[*count].name,
                    arr[*count].path, arr[*count].isabs ? "绝对" : "相对");
            (*count)++; added++;
        }
    }
    globfree(&g);
    return added;
}

int input_poll_mouse(mouse_t *m, mouse_ev_t *ev)
{
    if (m->fd < 0) return 0;
    memset(ev, 0, sizeof(*ev));
    struct input_event e[16];
    ssize_t r = read(m->fd, e, sizeof(e));
    if (r <= 0) return 0;
    int any = 0;
    for (size_t i = 0; i < (size_t)r / sizeof(e[0]); i++) {
        if (e[i].type == EV_REL) {
            if (e[i].code == REL_X) { ev->dx += e[i].value; any = 1; }
            if (e[i].code == REL_Y) { ev->dy += e[i].value; any = 1; }
        } else if (e[i].type == EV_ABS) {
            if (e[i].code == ABS_X || e[i].code == ABS_MT_POSITION_X) { ev->ax = e[i].value; ev->have_abs = 1; any = 1; }
            if (e[i].code == ABS_Y || e[i].code == ABS_MT_POSITION_Y) { ev->ay = e[i].value; ev->have_abs = 1; any = 1; }
        } else if (e[i].type == EV_KEY && e[i].code == BTN_LEFT && e[i].value == 1) {
            ev->left = 1; any = 1;
        } else if (e[i].type == EV_KEY && e[i].code == BTN_TOUCH && e[i].value == 1) {
            ev->left = 1; any = 1;              /* 触摸屏"按下"等价于左键 */
        }
    }
    return any;
}

/* evdev 字母键码（注意不连续：A=30、B=48、Q=16、W=17、Z=44） */
static const int kc_letter[26] = {
    30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
    49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44
};

/* ---------------- 键盘布局（第六十八轮） ----------------
 * 之前只有一套 US 键位表：DE 用户按 y 出 'y'（应为 z）、ä/ö/ü 根本打不出来；FR 的
 * a/q、z/w、m 全错位 —— 机器能跑、人打不出字，这是"在所有物理机上都能跑"里最硬的一块。
 * 做法：以"US 布局下这个物理位置输出的字符"作为规范名（物理位置不变，只有输出变），
 * 布局表只描述"该位置输出什么、Shift 时输出什么"。表项可以是多字节 UTF-8（ü/é/ç），
 * 所以对外接口从"返回一个字节"改成"返回一个串"（input_key_utf8）。 */
typedef struct { char us; const char *base; const char *shift; } lay_entry_t;

/* 德国 QWERTZ（第六十八轮修订：整表逐键取自 /usr/share/X11/xkb/symbols/de 的 basic 段）。
 * 上一版漏了数字排：DE 下 Shift+7 才是 '/'，漏了它连 /kbd 都打不出来（实测踩到）。 */
static const lay_entry_t lay_de[] = {
    { '2', "2", "\"" }, { '3', "3", "\u00a7" }, { '6', "6", "&" }, { '7', "7", "/" },
    { '8', "8", "(" }, { '9', "9", ")" }, { '0', "0", "=" },
    { '-', "\u00df", "?" }, { '=', "\u00b4", "`" },
    { 'y', "z", "Z" }, { 'z', "y", "Y" },
    { '[', "\u00fc", "\u00dc" }, { ']', "+", "*" },
    { ';', "\u00f6", "\u00d6" }, { '\'', "\u00e4", "\u00c4" },
    { '`', "^", "\u00b0" }, { '\\', "#", "'" },
    { ',', ",", ";" }, { '.', ".", ":" }, { '/', "-", "_" },
    { 0, 0, 0 }
};

/* 法国 AZERTY（同样逐键取自 xkb symbols/fr）：a/q、z/w 对调，m 在 US 的 ';' 位置，
 * 数字排不按 Shift 出 &é"'(-è_çà，按 Shift 才出数字 1..0 */
static const lay_entry_t lay_fr[] = {
    { '1', "&", "1" }, { '2', "\u00e9", "2" }, { '3', "\"", "3" }, { '4', "'", "4" },
    { '5', "(", "5" }, { '6', "-", "6" }, { '7', "\u00e8", "7" }, { '8', "_", "8" },
    { '9', "\u00e7", "9" }, { '0', "\u00e0", "0" }, { '-', ")", "\u00b0" },
    { 'q', "a", "A" }, { 'w', "z", "Z" }, { 'a', "q", "Q" }, { 'z', "w", "W" },
    { '[', "^", "\u00a8" }, { ']', "$", "\u00a3" },
    { ';', "m", "M" }, { '\'', "\u00f9", "%" }, { '`', "\u00b2", "~" },
    { '\\', "*", "\u00b5" },
    { 'm', ",", "?" }, { ',', ";", "." }, { '.', ":", "/" }, { '/', "!", "\u00a7" },
    { 0, 0, 0 }
};

typedef struct { const char *name; const lay_entry_t *tab; } layout_t;
static const layout_t g_layouts[] = {
    { "us", NULL },          /* NULL = 恒等：US 就是规范名本身 */
    { "de", lay_de },
    { "fr", lay_fr },
};
#define LAYOUT_N ((int)(sizeof(g_layouts) / sizeof(g_layouts[0])))
static int g_layout = 0;

/* 认 "de"、"DE"、"de-de"、"de_DE.UTF-8"、"fr"…；只取前两位比对，后缀不管是 '-'/'_'/'.'
 * 还是不认就退回 us。返回 1 = 认识，0 = 不认识（调用方负责记一行日志，别静默吞掉） */
int input_layout_set(const char *name)
{
    if (!name || !*name) { g_layout = 0; return 0; }
    char a = name[0], b = name[1];
    if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
    if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
    for (int i = 0; i < LAYOUT_N; i++) {
        if (g_layouts[i].name[0] == a && g_layouts[i].name[1] == b) { g_layout = i; return 1; }
    }
    g_layout = 0;
    return 0;
}
const char *input_layout_get(void) { return g_layouts[g_layout].name; }
int input_layout_count(void) { return LAYOUT_N; }
const char *input_layout_name(int i) { return (i >= 0 && i < LAYOUT_N) ? g_layouts[i].name : 0; }

static const lay_entry_t *lay_find(unsigned char us)
{
    const lay_entry_t *t = g_layouts[g_layout].tab;
    if (!t) return NULL;
    for (int i = 0; t[i].us; i++) if ((unsigned char)t[i].us == us) return &t[i];
    return NULL;
}

/* 规范（US）字符：物理位置 -> 该键在 US 布局下打出来的字符 */
static unsigned char us_char(int code)
{
    for (int i = 0; i < 26; i++) if (kc_letter[i] == code) return (unsigned char)('a' + i);
    if (code >= KEY_1 && code <= KEY_9) return (unsigned char)('1' + (code - KEY_1));
    if (code == KEY_0) return '0';
    if (code == KEY_SPACE) return ' ';
    if (code == KEY_MINUS) return '-';
    if (code == KEY_EQUAL) return '=';
    if (code == KEY_DOT) return '.';
    if (code == KEY_COMMA) return ',';
    if (code == KEY_SLASH) return '/';
    if (code == KEY_SEMICOLON) return ';';
    if (code == KEY_APOSTROPHE) return '\'';
    if (code == KEY_LEFTBRACE) return '[';
    if (code == KEY_RIGHTBRACE) return ']';
    if (code == KEY_BACKSLASH) return '\\';
    if (code == KEY_GRAVE) return '`';
    if (code >= KEY_KP1 && code <= KEY_KP9) return (unsigned char)('1' + (code - KEY_KP1));
    if (code == KEY_KP0) return '0';
    return 0;
}

/* US 布局下 Shift 出来的符号（字母大写另算） */
static unsigned char us_shift(int code)
{
    switch (code) {
    case KEY_1: return '!'; case KEY_2: return '@'; case KEY_3: return '#';
    case KEY_4: return '$'; case KEY_5: return '%'; case KEY_6: return '^';
    case KEY_7: return '&'; case KEY_8: return '*'; case KEY_9: return '(';
    case KEY_0: return ')'; case KEY_MINUS: return '_'; case KEY_EQUAL: return '+';
    case KEY_LEFTBRACE: return '{'; case KEY_RIGHTBRACE: return '}';
    case KEY_BACKSLASH: return '|'; case KEY_SEMICOLON: return ':';
    case KEY_APOSTROPHE: return '"'; case KEY_COMMA: return '<';
    case KEY_DOT: return '>'; case KEY_SLASH: return '?'; case KEY_GRAVE: return '~';
    default: return 0;
    }
}

/* 物理键 + 布局 + Shift -> UTF-8 串（返回字节数，0 = 这个键不出字符） */
int input_key_utf8(int code, int shift, char *out, int cap)
{
    if (!out || cap < 2) return 0;
    unsigned char us = us_char(code);
    if (!us) return 0;
    const lay_entry_t *e = lay_find(us);
    const char *t = NULL;
    if (e) t = shift ? e->shift : e->base;
    if (!t) {
        if (shift) {
            unsigned char sy = us_shift(code);
            if (sy) { out[0] = (char)sy; out[1] = 0; return 1; }
            if (us >= 'a' && us <= 'z') { out[0] = (char)(us - 32); out[1] = 0; return 1; }  /* 字母大写 */
            return 0;
        }
        out[0] = (char)us; out[1] = 0; return 1;
    }
    int n = (int)strlen(t);
    if (n <= 0 || n >= cap) return 0;
    memcpy(out, t, (size_t)n + 1);
    return n;
}

/* 布局下的单字节字符（多字节的返回 0，调用方要用 input_key_utf8 拿整串） */
unsigned char input_key_char(int code) { char b[8]; return (input_key_utf8(code, 0, b, sizeof(b)) == 1) ? (unsigned char)b[0] : 0; }
unsigned char input_key_shift(int code) { char b[8]; return (input_key_utf8(code, 1, b, sizeof(b)) == 1) ? (unsigned char)b[0] : 0; }

/* 字符 -> 物理键码（AGO_KEYS 回放用）。布局下 'z' 在 DE 是物理 KEY_Y 的位置，
 * 所以必须反查布局表；大写按小写处理（Shift 由回放侧另设） */
static int code_for_us_char(unsigned char us)
{
    if (us >= 'a' && us <= 'z') return kc_letter[us - 'a'];
    if (us >= '1' && us <= '9') return KEY_1 + (us - '1');
    if (us == '0') return KEY_0;
    if (us == ' ') return KEY_SPACE;
    switch (us) {
    case '-': return KEY_MINUS; case '=': return KEY_EQUAL; case '.': return KEY_DOT;
    case ',': return KEY_COMMA; case '/': return KEY_SLASH; case ';': return KEY_SEMICOLON;
    case '\'': return KEY_APOSTROPHE; case '[': return KEY_LEFTBRACE; case ']': return KEY_RIGHTBRACE;
    case '\\': return KEY_BACKSLASH; case '`': return KEY_GRAVE;
    default: return 0;
    }
}

int input_char_key(char c)
{
    unsigned char lc = (unsigned char)c;
    if (lc >= 'A' && lc <= 'Z') lc = (unsigned char)(lc + 32);
    int code = code_for_us_char(lc);
    if (!code) return 0;
    const lay_entry_t *t = g_layouts[g_layout].tab;
    if (t) {                                     /* 找到"哪个位置会打出这个字符" */
        for (int i = 0; t[i].us; i++) {
            if (t[i].base && strlen(t[i].base) == 1 && (unsigned char)t[i].base[0] == lc) {
                int c2 = code_for_us_char((unsigned char)t[i].us);
                if (c2) return c2;
            }
        }
    }
    return code;
}

int input_key_shifted(kbd_t *kb) { return kb ? kb->last_shift : 0; }
int input_key_ctrl(kbd_t *kb) { return kb ? kb->last_ctrl : 0; }
int input_key_alt(kbd_t *kb) { return kb ? kb->last_alt : 0; }
