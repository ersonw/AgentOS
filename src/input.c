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

int input_char_key(char c)
{
    if (c >= 'a' && c <= 'z') return kc_letter[c - 'a'];
    if (c >= 'A' && c <= 'Z') return kc_letter[c - 'A'];
    if (c == ' ') return KEY_SPACE;
    if (c >= '1' && c <= '9') return KEY_1 + (c - '1');
    if (c == '0') return KEY_0;
    
    return 0;
}

/* 键码 -> ASCII；必须反查表，用区间判断会漏掉 q/w/e/r/t/y/u/i/o/p */
unsigned char input_key_char(int code)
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

/* 第六十轮：Shift 版 ASCII（US 布局）。键码本来就是物理位置，Shift 只改"打出来什么"。 */
unsigned char input_key_shift(int code)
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

int input_key_shifted(kbd_t *kb) { return kb ? kb->last_shift : 0; }
int input_key_ctrl(kbd_t *kb) { return kb ? kb->last_ctrl : 0; }
int input_key_alt(kbd_t *kb) { return kb ? kb->last_alt : 0; }
