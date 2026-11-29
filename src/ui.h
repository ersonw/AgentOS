/* ui.h — 对话框布局（无桌面，全部自绘） */
#ifndef UI_H
#define UI_H

#include "agentos.h"

#define UI_MAXLINE 64
#define UI_MAXHIST 512

typedef struct {
    char text[UI_MAXLINE][256];
    uint32_t color[UI_MAXLINE];
    int n;
    int scroll;          /* 行偏移 */
} ui_hist_t;

typedef struct {
    /* 状态栏 */
    char model[64];
    char quant[24];
    char backend[24];
    float tok_s;
    int vram_used_mb, vram_total_mb;
    int ctx_used, ctx_total;

    /* 会话 */
    ui_hist_t hist;

    /* 输入 */
    char input[256];
    char pinyin[32];              /* 正在输入的拼音 */
    char cand[9][24];
    int ncand, sel;

    /* 运行态 */
    int busy;
    char status[64];
} ui_state_t;

void ui_init(ui_state_t *s);
void ui_hist_add(ui_state_t *s, const char *text, uint32_t color);
void ui_set_status(ui_state_t *s, const char *fmt, ...);

/* 渲染整帧到 fb（含状态栏、历史、输入区、候选条） */
void ui_render(fb_t *fb, text_t *t, ui_state_t *s);

#endif
