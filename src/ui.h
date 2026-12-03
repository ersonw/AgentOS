/* ui.h — 对话框布局（无桌面，全部自绘） */
#ifndef UI_H
#define UI_H

#include "agentos.h"

#define UI_MAXLINE 64
#define UI_MAXHIST 512

typedef struct {
    char text[UI_MAXHIST][1024];   /* 第九十五轮：环形上限是 UI_MAXHIST=512，数组却只有 UI_MAXLINE=64，
                                      * /skill list 一次加 70 行就越界写坏 hist.n（QEMU 实测 segfault）。 */
    uint32_t color[UI_MAXHIST];
    int n;
    int scroll;          /* 行偏移 */
    unsigned long rev;   /* 内容版本：流式重画同一行号时 TUI 也必须重绘 */
} ui_hist_t;

typedef struct {
    /* 状态栏 */
    char model[64];
    char quant[24];
    char backend[96];   /* 第七十六轮：原来 24 字节把 probe 的判定句截成"engine-fail n=0 exit=-9"这种半句 */
    char net[64];       /* 第八十九轮：网络单独一栏，别再覆盖 backend（原来 net_up 直接写 backend，后端判定句被顶掉） */
    float tok_s;
    int vram_used_mb, vram_total_mb;
    int ctx_used, ctx_total;

    /* 会话 */
    ui_hist_t hist;

    /* 输入 */
    char input[256];
    int  icur;                    /* 光标所在字节偏移（第六十一轮：真键盘能左右移动再改错字） */
    char pinyin[32];              /* 正在输入的拼音 */
    char cand[9][24];
    int ncand, sel;

    /* 运行态 */
    int busy;
    char status[64];
} ui_state_t;

void ui_init(ui_state_t *s);
void ui_hist_add(ui_state_t *s, const char *text, uint32_t color);
/* 流式推理的临时重画：只进内存，不写 /var/agent/hist.log，避免每 100 ms 一次 fsync。 */
void ui_hist_set_transient(int on);
void ui_set_status(ui_state_t *s, const char *fmt, ...);

/* 第八十八轮：对话历史跨重启保留。set_store 给出落盘文件（/var/agent 可写时才设）；
 * load 把上次会话的最后若干条读回内存，并在末尾加一条分隔行。 */
void ui_hist_set_store(const char *path);
int  ui_hist_load(ui_state_t *s, const char *path);

/* 第九十六轮：agent 执行自身斜杠命令时，把 ui_hist_add 的输出截到缓冲区，
 * 不污染真实对话历史；用于把 /version、/skill list 等结果喂回模型。 */
void ui_capture_begin(char *out, size_t cap);
size_t ui_capture_end(void);

/* 渲染整帧到 fb（含状态栏、历史、输入区、候选条） */
void ui_render(fb_t *fb, text_t *t, ui_state_t *s);
/* 「发送」按钮矩形（与 draw_input 里的绘制保持同源）；返回 1 表示 (x,y) 命中 */
void ui_send_button_rect(const fb_t *fb, int *bx, int *by, int *bw, int *bh);
int  ui_send_button_hit(const fb_t *fb, int x, int y);

#endif
