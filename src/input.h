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

int           input_poll_key(kbd_t *kb);                          /* 返回 KEY_* 或 0 */
unsigned char input_key_char(int code);                           /* 键码 -> ASCII 或 0 */
int           input_char_key(char c);                             /* ASCII -> 键码 或 0 */

#endif
