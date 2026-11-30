/* fb.c — 帧缓冲：/dev/fb0 实名设备 + 离屏内存两种后端
 *
 * 真机上 framebuffer 不保证是 32bpp：GRUB 的 `set gfxpayload=1024x768x24`
 * 出来的是 24bpp（3 字节/像素、line_length=3072），UEFI GOP 多半 32bpp，
 * 老显卡 16bpp。早期版本一律按 4 字节/像素写，结果 24bpp 下每个像素都错位、
 * 一行写 4096 字节直接盖到下一行——状态栏文字被撕成重影（账本 E50）。
 * 所以这里所有读写都走 px_get/px_put，按 bpp 分派。
 */
#include "agentos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>

int fb_open_dev(fb_t *fb, const char *path)
{
    memset(fb, 0, sizeof(*fb));
    fb->fd = open(path, O_RDWR);
    if (fb->fd < 0) return -1;

    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &vi) < 0 ||
        ioctl(fb->fd, FBIOGET_FSCREENINFO, &fi) < 0) {
        close(fb->fd); fb->fd = -1; return -1;
    }
    fb->w = (int)vi.xres;
    fb->h = (int)vi.yres;
    fb->bpp = (int)vi.bits_per_pixel;
    fb->bpx = (fb->bpp + 7) / 8;
    fb->stride = (int)fi.line_length;
    if (fb->stride <= 0) fb->stride = fb->w * fb->bpx;
    fb->xoff = (int)vi.xoffset;
    fb->yoff = (int)vi.yoffset;

    int virt_h = (int)vi.yres_virtual;
    if (virt_h < fb->h) virt_h = fb->h;
    fb->map_len = (size_t)fb->stride * (size_t)virt_h;
    fb->map = mmap(NULL, fb->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->map == MAP_FAILED) { fb->map = NULL; close(fb->fd); fb->fd = -1; return -1; }
    /* 可见窗口起点：显存里 yoffset 行 + xoffset 像素 */
    fb->pix = fb->map + (size_t)fb->yoff * (size_t)fb->stride + (size_t)fb->xoff * (size_t)fb->bpx;
    return 0;
}

int fb_open_mem(fb_t *fb, int w, int h)
{
    memset(fb, 0, sizeof(*fb));
    fb->fd = -1;
    fb->w = w; fb->h = h; fb->bpp = 32; fb->bpx = 4; fb->stride = w * 4;
    fb->map_len = (size_t)fb->stride * h;
    fb->pix = fb->map = calloc(fb->map_len, 1);
    return fb->pix ? 0 : -1;
}

void fb_close(fb_t *fb)
{
    if (!fb->map) return;
    if (fb->fd >= 0) munmap(fb->map, fb->map_len);
    else free(fb->map);
    fb->map = fb->pix = NULL;
}

/* 一个像素的读/写：按 bpp 分派，颜色一律 0x00RRGGBB */
static void px_put(fb_t *fb, int x, int y, uint32_t c)
{
    unsigned char *p = fb->pix + (size_t)y * (size_t)fb->stride + (size_t)x * (size_t)fb->bpx;
    switch (fb->bpp) {
    case 32: p[0] = (unsigned char)c; p[1] = (unsigned char)(c >> 8);
             p[2] = (unsigned char)(c >> 16); p[3] = 0; break;
    case 24: p[0] = (unsigned char)c; p[1] = (unsigned char)(c >> 8);
             p[2] = (unsigned char)(c >> 16); break;
    case 16: { uint16_t v = (uint16_t)(((c >> 19 & 0x1F) << 11) |
                                       ((c >> 10 & 0x3F) << 5) |
                                       ((c >> 3  & 0x1F)));
               p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); break; }
    case 15: { uint16_t v = (uint16_t)(((c >> 19 & 0x1F) << 10) |
                                       ((c >> 11 & 0x1F) << 5) |
                                       ((c >> 3  & 0x1F)));
               p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); break; }
    default: break;
    }
}

static uint32_t px_get(const fb_t *fb, int x, int y)
{
    const unsigned char *p = fb->pix + (size_t)y * (size_t)fb->stride + (size_t)x * (size_t)fb->bpx;
    switch (fb->bpp) {
    case 32: case 24:
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    case 15: case 16: {
        uint16_t v = (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
        int r, g, b;
        if (fb->bpp == 16) { r = (v >> 11) & 0x1F; g = (v >> 5) & 0x3F; b = v & 0x1F; }
        else               { r = (v >> 10) & 0x1F; g = (v >> 5) & 0x1F; b = v & 0x1F; }
        return (uint32_t)((r << 3 | r >> 2) << 16) |
               (uint32_t)((g << 2 | g >> 4) << 8) |
               (uint32_t)(b << 3 | b >> 2);
    }
    default: return 0;
    }
}

uint32_t fb_get(const fb_t *fb, int x, int y)
{
    if (x < 0 || y < 0 || x >= fb->w || y >= fb->h) return 0;
    return px_get(fb, x, y);
}

void fb_px(fb_t *fb, int x, int y, uint32_t c)
{
    if (x < 0 || y < 0 || x >= fb->w || y >= fb->h) return;
    px_put(fb, x, y, c & 0x00FFFFFF);
}

void fb_fill(fb_t *fb, int x, int y, int w, int h, uint32_t c)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > fb->w ? fb->w : x + w;
    int y1 = y + h > fb->h ? fb->h : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    for (int j = y0; j < y1; j++)
        for (int i = x0; i < x1; i++) px_put(fb, i, j, c & 0x00FFFFFF);
}

void fb_clear(fb_t *fb, uint32_t c) { fb_fill(fb, 0, 0, fb->w, fb->h, c); }

void fb_hline(fb_t *fb, int x, int y, int w, uint32_t c) { fb_fill(fb, x, y, w, 1, c); }
void fb_vline(fb_t *fb, int x, int y, int h, uint32_t c) { fb_fill(fb, x, y, 1, h, c); }

void fb_box(fb_t *fb, int x, int y, int w, int h, uint32_t c)
{
    fb_hline(fb, x, y, w, c);
    fb_hline(fb, x, y + h - 1, w, c);
    fb_vline(fb, x, y, h, c);
    fb_vline(fb, x + w - 1, y, h, c);
}

/* 导出 PPM（可 scale 放大，便于肉眼验收无头渲染结果） */
int fb_write_ppm(const fb_t *fb, const char *path, int scale)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    int ow = fb->w * scale, oh = fb->h * scale;
    fprintf(fp, "P6\n%d %d\n255\n", ow, oh);
    for (int y = 0; y < oh; y++) {
        int sy = y / scale;
        for (int x = 0; x < ow; x++) {
            int sx = x / scale;
            uint32_t c = px_get(fb, sx, sy);
            unsigned char rgb[3] = { (unsigned char)((c >> 16) & 0xFF),
                                     (unsigned char)((c >> 8) & 0xFF),
                                     (unsigned char)c };
            fwrite(rgb, 1, 3, fp);
        }
    }
    fclose(fp);
    return 0;
}
