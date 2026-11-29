/* fb.c — 帧缓冲：/dev/fb0 实名设备 + 离屏内存两种后端 */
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
    fb->stride = (int)fi.line_length;
    size_t len = (size_t)fb->stride * fb->h;
    fb->pix = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->pix == MAP_FAILED) { close(fb->fd); fb->fd = -1; fb->pix = NULL; return -1; }
    return 0;
}

int fb_open_mem(fb_t *fb, int w, int h)
{
    memset(fb, 0, sizeof(*fb));
    fb->fd = -1;
    fb->w = w; fb->h = h; fb->bpp = 32; fb->stride = w * 4;
    fb->pix = calloc((size_t)fb->stride * h, 1);
    return fb->pix ? 0 : -1;
}

void fb_close(fb_t *fb)
{
    if (!fb->pix) return;
    if (fb->fd >= 0) munmap(fb->pix, (size_t)fb->stride * fb->h);
    else free(fb->pix);
    fb->pix = NULL;
}

void fb_px(fb_t *fb, int x, int y, uint32_t c)
{
    if (x < 0 || y < 0 || x >= fb->w || y >= fb->h) return;
    *(uint32_t *)(fb->pix + (size_t)y * fb->stride + (size_t)x * 4) = c & 0x00FFFFFF;
}

void fb_fill(fb_t *fb, int x, int y, int w, int h, uint32_t c)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > fb->w ? fb->w : x + w;
    int y1 = y + h > fb->h ? fb->h : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    for (int j = y0; j < y1; j++) {
        uint32_t *row = (uint32_t *)(fb->pix + (size_t)j * fb->stride) + x0;
        for (int i = x0; i < x1; i++) row[i - x0] = c & 0x00FFFFFF;
    }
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
            uint32_t c = *(uint32_t *)(fb->pix + (size_t)sy * fb->stride + (size_t)sx * 4);
            unsigned char rgb[3] = { (unsigned char)((c >> 16) & 0xFF),
                                     (unsigned char)((c >> 8) & 0xFF),
                                     (unsigned char)(c & 0xFF) };
            fwrite(rgb, 1, 3, fp);
        }
    }
    fclose(fp);
    return 0;
}
