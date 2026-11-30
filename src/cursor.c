/* cursor.c — 软件光标（无桌面环境靠它把"鼠标在哪"画出来）
 *
 * 做法是最老实的 save-under：记住光标下面那 12x16 像素，移动前先贴回去再画新位置。
 * 只在光标自己那一小块上读写，不整帧重绘——否则每次动 1 px 都要重排 1024x768。 */
#include "agentos.h"

#define CUR_W 12
#define CUR_H 16
#define CUR_MASK 0x001A1A1Au

static int  cx = -1, cy = -1;
static int  shown;
static uint32_t under[CUR_W * CUR_H];
static const fb_t *bound;

/* 箭头形状：1 = 黑边，2 = 填充 */
static const char shape[CUR_H][CUR_W + 1] = {
    "1           ",
    "11          ",
    "121         ",
    "1221        ",
    "12221       ",
    "122221      ",
    "1222221     ",
    "12222221    ",
    "122222221   ",
    "1222222221  ",
    "12222222221 ",
    "122222222221",
    "1222221     ",
    "122221      ",
    "12221       ",
    "1221        ",
};

static void put_mask(fb_t *fb, int x, int y)
{
    for (int j = 0; j < CUR_H; j++) {
        for (int i = 0; i < CUR_W; i++) {
            char ch = shape[j][i];
            if (ch == '0' || ch == ' ') continue;
            fb_px(fb, x + i, y + j, ch == '1' ? CUR_MASK : 0x00FFFFFFu);
        }
    }
}

void cursor_init(fb_t *fb, int x, int y)
{
    bound = fb;
    cx = x; cy = y;
    if (cx > fb->w - CUR_W) cx = fb->w - CUR_W;
    if (cy > fb->h - CUR_H) cy = fb->h - CUR_H;
    for (int j = 0; j < CUR_H; j++)
        for (int i = 0; i < CUR_W; i++)
            under[j * CUR_W + i] = fb_get(fb, cx + i, cy + j);
    put_mask(fb, cx, cy);
    shown = 1;
}

void cursor_hide(void)
{
    if (!shown || !bound) return;
    for (int j = 0; j < CUR_H; j++)
        for (int i = 0; i < CUR_W; i++)
            fb_px((fb_t *)bound, cx + i, cy + j, under[j * CUR_W + i]);
    shown = 0;
}

void cursor_show(void)
{
    if (shown || !bound) return;
    for (int j = 0; j < CUR_H; j++)
        for (int i = 0; i < CUR_W; i++)
            under[j * CUR_W + i] = fb_get(bound, cx + i, cy + j);
    put_mask((fb_t *)bound, cx, cy);
    shown = 1;
}

/* 移到新位置：先还原旧底，夹住边界，再存新底并画 */
void cursor_move(fb_t *fb, int x, int y)
{
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > fb->w - CUR_W) x = fb->w - CUR_W;
    if (y > fb->h - CUR_H) y = fb->h - CUR_H;
    cursor_hide();
    cx = x; cy = y;
    cursor_show();
}

int cursor_x(void) { return cx; }
int cursor_y(void) { return cy; }
