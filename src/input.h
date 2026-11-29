/* input.h — 键盘（evdev）接入 */
#ifndef AGENTOS_INPUT_H
#define AGENTOS_INPUT_H
#include <stddef.h>

typedef struct {
    int fd;
    char name[64];
    char path[64];
    int  pend[64];       /* 待处理键码：一次 read 拿到多个事件，不能只留最后一个 */
    int  npend;
} kbd_t;

int           input_open_kbd(kbd_t *kb, const char *force_path);  /* 成功返回 0 */
int           input_poll_key(kbd_t *kb);                          /* 返回 KEY_* 或 0 */
unsigned char input_key_char(int code);                           /* 键码 -> ASCII 或 0 */
int           input_char_key(char c);                             /* ASCII -> 键码 或 0 */

#endif
