/* input.c — USB/PS2 键盘接入（走 Linux 的 evdev）
 *
 * 不需要自己写 USB 协议：Linux 内核已有 xhci/uhci + usbhid，键盘表现为
 * /dev/input/eventN。这里只做两件事：找到「有 A~Z 和回车」的那个设备，
 * 再把 struct input_event 里的键码排队成字符。
 */
#include "input.h"

#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <glob.h>
#include <sys/ioctl.h>
#include <linux/input.h>

static int has_key(int fd, int code)
{
    unsigned char bits[(KEY_MAX + 7) / 8] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) < 0) return 0;
    return (bits[code / 8] >> (code % 8)) & 1;
}

int input_open_kbd(kbd_t *kb, const char *force_path)
{
    memset(kb, 0, sizeof(*kb));
    kb->fd = -1;

    const char *paths[64];
    glob_t g;
    int n = 0;
    if (force_path) {
        paths[n++] = force_path;
    } else if (glob("/dev/input/event*", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc && n < 60; i++) paths[n++] = g.gl_pathv[i];
    }

    for (int i = 0; i < n; i++) {
        int fd = open(paths[i], O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        if (!has_key(fd, KEY_A) || !has_key(fd, KEY_ENTER) || !has_key(fd, KEY_SPACE)) {
            close(fd);          /* 鼠标、电源键之类，跳过 */
            continue;
        }
        char name[80] = "keyboard";
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        kb->fd = fd;
        snprintf(kb->name, sizeof(kb->name), "%s", name);
        kb->path[0] = 0;
        snprintf(kb->path, sizeof(kb->path), "%s", paths[i]);
        if (!force_path) globfree(&g);
        return 0;
    }
    if (!force_path) globfree(&g);
    return -1;
}

/* 读一个按键（只取按下事件）；返回 0 = 本次没有，>0 = KEY_* 码 */
int input_poll_key(kbd_t *kb)
{
    if (kb->fd < 0) return 0;
    struct input_event ev[16];
    ssize_t r = read(kb->fd, ev, sizeof(ev));
    if (r <= 0) return 0;
    int got = 0;
    for (size_t i = 0; i < (size_t)r / sizeof(ev[0]); i++) {
        if (ev[i].type == EV_KEY && ev[i].value == 1) got = ev[i].code;
    }
    return got;
}

/* 键码 -> ASCII；不认识的返回 0 */
unsigned char input_key_char(int code)
{
    if (code >= KEY_A && code <= KEY_Z) return (unsigned char)('a' + (code - KEY_A));
    if (code >= KEY_1 && code <= KEY_9) return (unsigned char)('1' + (code - KEY_1));
    if (code == KEY_0)  return '0';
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
