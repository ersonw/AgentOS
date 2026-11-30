/* input.h — 键盘（evdev）接入：多键盘同时可用 + 运行期热插拔 */
#ifndef AGENTOS_INPUT_H
#define AGENTOS_INPUT_H
#include <stddef.h>

#define KBD_MAX 4

typedef struct {
    int fd;
    char name[64];
    char path[64];
    int  pend[64];       /* 待处理键码：一次 read 拿到多个事件，不能只留最后一个 */
    int  npend;
} kbd_t;

/* 打开当前所有"是键盘"的 /dev/input/event*（force_path 非空时只认这一个）。
 * 返回打开的个数（0 表示没有键盘）；每个新打开的都会打一行日志。 */
int  input_bind_keyboards(kbd_t *arr, int max, const char *force_path);
/* 补上新插入的键盘（热插拔），返回新增个数 */
int  input_rescan_keyboards(kbd_t *arr, int *count, int max);
/* 把所有 /dev/input/event* 的名字与"是否键盘"打一行日志（取证用） */
void input_log_devices(void);

/* ---- 鼠标 / 触摸（evdev）---- */
#define MOUSE_MAX 2

typedef struct {
    int  fd;
    char name[64];
    char path[64];
    int  isabs;            /* 1 = 绝对坐标（usb-tablet/触摸屏），0 = 相对（usb-mouse） */
    int  minx, maxx, miny, maxy;   /* 绝对值设备的物理量程（EVIOCGABS） */
} mouse_t;

typedef struct {
    int dx, dy;            /* 相对位移累计 */
    int ax, ay, have_abs;  /* 绝对坐标（原始量程） */
    int left;              /* 左键按下（1 = 本次有按下事件） */
} mouse_ev_t;

/* 打开所有"是鼠标/触摸"的结点；返回个数，每个新打开的打一行日志 */
int  input_bind_mice(mouse_t *arr, int max);
/* 热插拔补扫，策略同键盘 */
int  input_rescan_mice(mouse_t *arr, int *count, int max);
/* 取一个鼠标的累计事件；返回 1 = 有事件（*ev 已填） */
int  input_poll_mouse(mouse_t *m, mouse_ev_t *ev);

int           input_poll_key(kbd_t *kb);                          /* 返回 KEY_* 或 0 */
unsigned char input_key_char(int code);                           /* 键码 -> ASCII 或 0 */
int           input_char_key(char c);                             /* ASCII -> 键码 或 0 */

#endif
