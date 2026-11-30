/* agentos.h — AgentOS 公共接口
 * 单头文件，无外部依赖，C99。 */
#ifndef AGENTOS_H
#define AGENTOS_H

#include <stdint.h>
#include <stddef.h>
#include <time.h>

#ifndef AGENTOS_VERSION
#define AGENTOS_VERSION "1.0.0"
#endif
#include "apps.h"
#include "remote.h"
#include "update.h"
#include "sched.h"
#include "mcp.h"
#include "cdp.h"
#include "mem.h"

/* ---------- 日志 ---------- */
uint64_t ETICK(void);                       /* 墙钟毫秒，启动时刻为 0 */
void     logline(const char *fmt, ...);     /* [agent-init NNN ms] ...\n，带 fflush */

/* ---------- 颜色 ---------- */
#define C_BG        0x00101418u   /* 背景 */
#define C_PANEL     0x001A2026u   /* 面板 */
#define C_TEXT      0x00E6E6E6u
#define C_DIM       0x007A8288u
#define C_ACCENT    0x004EA1FFu   /* 强调：用户 / 工具 */
#define C_OK        0x004CC66Du
#define C_WARN      0x00E5A54Bu
#define C_BORDER    0x002A3239u

/* ---------- 帧缓冲 ---------- */
typedef struct {
    int w, h;          /* 可见像素（vi.xres / vi.yres） */
    int stride;        /* 字节/行（fi.line_length） */
    int bpp;           /* 15/16/24/32，真机 VESA/GOP 常见 24 */
    int bpx;           /* 字节/像素 = (bpp+7)/8 */
    int xoff, yoff;    /* vi.xoffset / vi.yoffset（像素），可见窗口在显存里的起点 */
    unsigned char *pix;/* 指向可见窗口第 0 行的起点（已加 yoff*stride + xoff*bpx） */
    unsigned char *map;/* mmap 基址（fb_close 用） */
    size_t map_len;
    int fd;            /* -1 = 内存模式 */
} fb_t;

int  fb_open_dev(fb_t *fb, const char *path);   /* /dev/fb0 实名设备 */
int  fb_open_mem(fb_t *fb, int w, int h);       /* 测试/离屏 */
void fb_close(fb_t *fb);
void fb_clear(fb_t *fb, uint32_t color);
void fb_fill(fb_t *fb, int x, int y, int w, int h, uint32_t color);
uint32_t fb_get(const fb_t *fb, int x, int y);
void fb_px(fb_t *fb, int x, int y, uint32_t color);
void fb_hline(fb_t *fb, int x, int y, int w, uint32_t color);
void fb_vline(fb_t *fb, int x, int y, int h, uint32_t color);
void fb_box(fb_t *fb, int x, int y, int w, int h, uint32_t color);
int  fb_write_ppm(const fb_t *fb, const char *path, int scale);

/* ---------- 数据分区 ---------- */
void datapart_pregrow(const char *rootdev);  /* 第一阶段：只改 MBR 让内核重读分区（此时盘还没挂） */
void datapart_setup(const char *rootdev);

/* 网络：挑真实存在的网口并跑 DHCP（见 src/net.c） */
int       net_pick_iface(char *out, size_t cap);
int       net_up(char *ifname, size_t ifcap, char *ip, size_t ipcap);   /* 返回 1=拿到 IPv4 */
int       net_run_pty(const char *shcmd, const char *logfile);           /* pty 里跑命令（wget 需要 tty） */
int       net_set_resolver(const char *dns_list);                          /* 写/bind-mount resolv.conf */
long      net_http_get(const char *url, const char *dst);                   /* 内置 http:// 下载，返回字节数 */

/* ---------- 软件光标 ---------- */
void cursor_init(fb_t *fb, int x, int y);
void cursor_hide(void);
void cursor_show(void);
void cursor_move(fb_t *fb, int x, int y);
int  cursor_x(void);
int  cursor_y(void);

/* ---------- 位图字体 ----------
 * 文件格式 AGF1：
 *   char magic[4]="AGF1"; u32 cell_w, cell_h, count;
 *   count × { u32 cp; u32 off; }   (off = 位图区字节偏移)
 *   位图区：count × (cell_h × ((cell_w+7)/8)) 字节, 行优先, MSB 在左
 */
typedef struct {
    int cell_w, cell_h;
    uint32_t count;
    uint32_t *cp;      /* 码点表（升序） */
    uint32_t *off;
    uint8_t  *bits;    /* 位图区 */
    size_t    bits_len;
} font_t;

int  font_load(font_t *f, const char *path);
void font_free(font_t *f);
int  font_has(const font_t *f, uint32_t cp);
void font_glyph(const font_t *f, uint32_t cp, uint8_t *out /*cell bytes*/);

/* ---------- 文本绘制 ---------- */
typedef struct {
    font_t *latin;     /* 8×16 ASCII */
    font_t *cjk;       /* 16×16 CJK */
    uint32_t fg;
} text_t;

int  text_width(const text_t *t, const char *s);           /* 以像素计 */
int  text_draw(fb_t *fb, const text_t *t, int x, int y, const char *s);
/* 折行绘制：返回消耗的行数 */
int  text_draw_wrap(fb_t *fb, const text_t *t, int x, int y, int maxw,
                    const char *s, int max_lines);
int  text_count_lines(const text_t *t, int maxw, const char *s);

/* ---------- 拼音输入法 ---------- */
#define IME_MAXCAND 9
typedef struct {
    const char *syllable;   /* 无声调音节，如 "ni" */
    const char *chars;      /* UTF-8 串，如 "你尼呢泥" */
} ime_entry_t;

typedef struct {
    const ime_entry_t *tab;
    int ntab;
    char buf[32];            /* 已输入字母 */
    char cand[IME_MAXCAND][24]; /* UTF-8 候选 */
    int ncand, sel;
} ime_t;

int  ime_load(ime_t *im, const char *path);   /* 文本表: ni<TAB>你尼呢… */
void ime_reset(ime_t *im);
int  ime_feed(ime_t *im, char ch);            /* 返回 1 = 候选已更新 */
int  ime_backspace(ime_t *im);
const char *ime_pick(ime_t *im, int idx);     /* 选中并清空，返回 UTF-8 */
const char *ime_top(ime_t *im);               /* 第一个候选 */

/* ---------- 审计哈希链 ---------- */
typedef struct { uint64_t tick; uint32_t op_hash; uint32_t prev; } audit_ent_t;
typedef struct { audit_ent_t ring[4096]; uint32_t head, tail; uint32_t chain; } audit_t;

void audit_init(audit_t *a);
int  audit_open_log(const char *path);   /* 0=落盘成功，-1=打开失败（仅内存） */
uint32_t audit_append(audit_t *a, uint64_t tick, const char *op);
uint32_t audit_hash(const char *s);

/* ---------- 智能体 ---------- */
#define OP_SAY   0x01
#define OP_OBS   0x02
#define OP_EXEC  0x03
#define OP_SPAWN 0x04
#define OP_KILL  0x05
#define OP_WAIT  0x06
#define OP_MEMW  0x07
#define OP_MEMR  0x08
#define OP_HALT  0x09

typedef struct {
    uint8_t op, cap_req;
    uint16_t tool_id, arg_off, arg_len;
} op_rec_t;   /* 8 字节，与 ABI 对齐 */

typedef struct {
    uint8_t cap_mask;      /* FS_R|FS_W|NET|EXEC|SPAWN|HALT */
    uint64_t step;
    int degraded;
    audit_t audit;
} agent_t;

#define CAP_FS_R  0x01
#define CAP_FS_W  0x02
#define CAP_NET   0x04
#define CAP_EXEC  0x08
#define CAP_SPAWN 0x10
#define CAP_HALT  0x20

int  op_parse(const char *line, op_rec_t *op, char *args, size_t argcap);
int  op_validate(const agent_t *a, const op_rec_t *op);
int  op_dispatch(agent_t *a, const op_rec_t *op, const char *args, char *obs, size_t obscap);

#endif /* AGENTOS_H */
