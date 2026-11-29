/* ui_demo.c — 无头渲染一帧完整对话框到 PPM（验收用） */
#include "../src/agentos.h"
#include "../src/ui.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "font";
    const char *out = argc > 2 ? argv[2] : "ui.ppm";

    char p1[512], p2[512];
    snprintf(p1, sizeof(p1), "%s/latin8x16.fnt", dir);
    snprintf(p2, sizeof(p2), "%s/cjk16.fnt", dir);

    font_t latin, cjk;
    if (font_load(&latin, p1) < 0) { fprintf(stderr, "load %s failed\n", p1); return 1; }
    if (font_load(&cjk, p2) < 0)    { fprintf(stderr, "load %s failed\n", p2); return 1; }

    fb_t fb;
    if (fb_open_mem(&fb, 1024, 640) < 0) return 1;

    text_t t = { &latin, &cjk, C_TEXT };

    ui_state_t s;
    ui_init(&s);
    snprintf(s.model, sizeof(s.model), "qwen2.5-0.5b-instruct");
    snprintf(s.quant, sizeof(s.quant), "Q4_K_M");
    snprintf(s.backend, sizeof(s.backend), "CPU/AVX512");
    s.tok_s = 54.6;
    s.vram_used_mb = 0; s.vram_total_mb = 0;
    s.ctx_used = 96; s.ctx_total = 4096;

    ui_hist_add(&s, "你> 列出 /models 里最大的三个模型", C_ACCENT);
    ui_hist_add(&s, "◆ 正在调用 fs.list   cap:FS_R   tick=17", C_WARN);
    ui_hist_add(&s, "◆ 结果: 3 项   审计链 0x9f21c7d3", C_WARN);
    ui_hist_add(&s, "AI> 1. qwen3-32b-q4.gguf (19 GB)\n2. qwen2.5-14b-q4.gguf (9 GB)\n3. llama3-8b-q4.gguf (4.4 GB)", C_TEXT);
    ui_hist_add(&s, "你> 两张显卡能不能同时装下 1 和 2", C_ACCENT);
    ui_hist_add(&s, "AI> 不能装进同一张图。32B-Q4 需 19 GB + 1 GB 上下文，14B-Q4 需 9 GB + 0.75 GB。两张 24 GB 卡各自独立跑可以，跨厂商不支持层切分。", C_TEXT);

    /* 真实调用 IME 引擎，产出候选 */
    ime_t im;
    if (ime_load(&im, "font/pinyin.tsv") > 0) {
        const char *keys = "nihao";
        for (const char *k = keys; *k; k++) ime_feed(&im, *k);
        snprintf(s.pinyin, sizeof(s.pinyin), "%s", im.buf);
        for (int i = 0; i < im.ncand && i < 9; i++)
            snprintf(s.cand[i], sizeof(s.cand[i]), "%s", im.cand[i]);
        s.ncand = im.ncand; s.sel = 0;
    }
    snprintf(s.input, sizeof(s.input), "帮我看看 ");
    ui_set_status(&s, "已连接引擎 - 后端 CPU/AVX512 - 确定性开");

    ui_render(&fb, &t, &s);
    if (fb_write_ppm(&fb, out, 1) < 0) return 1;
    printf("rendered %dx%d -> %s (latin cells=%u cjk cells=%u, ime candidates=%d: %s)\n",
           fb.w, fb.h, out, latin.count, cjk.count, s.ncand,
           s.ncand ? s.cand[0] : "-");
    fb_close(&fb);
    font_free(&latin); font_free(&cjk);
    return 0;
}
