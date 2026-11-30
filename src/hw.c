/* hw.c — 硬件探测与后端装配
 *
 * 目标：同一个镜像装到任何一台物理机上都能起来，并尽量用上它自己的算力。
 * 做法不是猜，而是读机器上真实存在的东西：
 *   /proc/cpuinfo       -> 有没有 avx2 / avx512
 *   /dev/nvidia0        -> N 卡闭源驱动在不在（CUDA 后端能用）
 *   /sys/class/drm/<card>/device/vendor -> 显卡 vendor（0x10de=NVIDIA, 0x1002=AMD, 0x8086=Intel）
 *   /dev/dri/renderD*   -> 有 DRM 渲染节点（Vulkan 后端能用）
 * 然后从 /opt/agentos/lib/backends/<变体> 里挑一个能用的目录，拼成 GGML_BACKEND_PATH。
 */
#include "hw.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <glob.h>

static int path_exists(const char *p) { return access(p, F_OK) == 0; }

/* 从 sysfs 读显卡 vendor id */
static int gpu_vendor(unsigned *vid)
{
    glob_t g;
    if (glob("/sys/class/drm/card*/device/vendor", 0, NULL, &g) != 0) return 0;
    int found = 0;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        FILE *f = fopen(g.gl_pathv[i], "r");
        if (!f) continue;
        unsigned v = 0;
        if (fscanf(f, "0x%x", &v) == 1) { *vid = v; found = 1; }
        fclose(f);
        if (found) break;
    }
    globfree(&g);
    return found;
}

int hw_cpu_tier(void)
{
    /* 用编译器内建（gcc/clang 都支持），不依赖 /proc 的字段顺序。
     * aarch64 上没有 __builtin_cpu_*（那是 x86 专有），交叉编译直接 ld 报 undefined；
     * arm64 的 ggml 变体按 NEON/SVE 走，这里只分 base/高层两级，避免瞎选变体。 */
#if defined(__aarch64__)
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[256];
        int sve = 0, asimd = 0;
        while (fgets(line, sizeof(line), f)) {
            if (strstr(line, "sve")) sve = 1;
            if (strstr(line, "asimd")) asimd = 1;
        }
        fclose(f);
        if (sve) return HW_CPU_AVX512;     /* 复用高层枚举位：表示"有更高位宽向量" */
        if (asimd) return HW_CPU_AVX2;     /* NEON 属于所有 arm64 的基线，但 ggml 有 neon 变体 */
    }
    return HW_CPU_BASE;
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx512f")) return HW_CPU_AVX512;
    if (__builtin_cpu_supports("avx2"))    return HW_CPU_AVX2;
    return HW_CPU_BASE;
#else
    return HW_CPU_BASE;
#endif
}

int hw_gpu_kind(void)
{
    if (path_exists("/dev/nvidia0") || path_exists("/dev/nvidiactl")) return HW_GPU_NVIDIA;
    unsigned vid = 0;
    if (gpu_vendor(&vid)) {
        if (vid == 0x1002) return HW_GPU_AMD;
        if (vid == 0x10de) return HW_GPU_NVIDIA;
        if (vid == 0x8086) return HW_GPU_INTEL;
    }
    if (path_exists("/dev/dri/renderD128")) return HW_GPU_DRM;
    return HW_GPU_NONE;
}

/* 选后端目录：GPU 优先（更快），没有再退到 CPU 变体。
 * 只选「机器上确实存在」的目录，缺了就往下退，绝不假设它存在。 */
/* 一个后端目录「算数」的判断必须看它自己的库名：
 * cuda 目录里是 libggml-cuda.so.1，hip 是 libggml-hip.so.1，vulkan 是 libggml-vulkan.so.1，
 * CPU 变体才是 libggml-cpu.so.1。曾经这里统一探 libggml-cpu.so.1，
 * 于是 GPU 目录永远"不存在"，编好了的 CUDA 后端一次都没被选中过。 */
static int dir_has_backend(const char *dir, const char *stem)
{
    char p[300];
    const char *suffix[] = { ".so.1", ".so", NULL };
    for (int i = 0; suffix[i]; i++) {
        snprintf(p, sizeof(p), "%s/%s%s", dir, stem, suffix[i]);
        if (access(p, R_OK) == 0) return 1;
    }
    return 0;
}

const char *hw_pick_backend(char *out, size_t cap, char *why, size_t whycap)
{
    int gpu = hw_gpu_kind();
    int cpu = hw_cpu_tier();

    /* GPU 优先，但链条是「专用后端 → Vulkan 兜底 → CPU 变体」：
     * N 卡没装 cuda 后端时还能试 vulkan；A 卡的 hip 没编出来同理。 */
    struct pickent { const char *dir; const char *stem; const char *tag; } chain[8];
    int n = 0;
    switch (gpu) {
    case HW_GPU_NVIDIA:
        chain[n++] = (struct pickent){"/opt/agentos/lib/backends/cuda", "libggml-cuda", "GPU 后端"};
        chain[n++] = (struct pickent){"/opt/agentos/lib/backends/vulkan", "libggml-vulkan", "GPU 后端"};
        break;
    case HW_GPU_AMD:
        chain[n++] = (struct pickent){"/opt/agentos/lib/backends/hip", "libggml-hip", "GPU 后端"};
        chain[n++] = (struct pickent){"/opt/agentos/lib/backends/vulkan", "libggml-vulkan", "GPU 后端"};
        break;
    default:   /* Intel / 未知 DRM 节点 / 无独显：Vulkan 是最可能有效的路径 */
        chain[n++] = (struct pickent){"/opt/agentos/lib/backends/vulkan", "libggml-vulkan", "GPU 后端"};
        break;
    }
    if (cpu >= HW_CPU_AVX512) chain[n++] = (struct pickent){"/opt/agentos/lib/backends/avx512", "libggml-cpu", "CPU 后端"};
    if (cpu >= HW_CPU_AVX2)   chain[n++] = (struct pickent){"/opt/agentos/lib/backends/avx2",   "libggml-cpu", "CPU 后端"};
    chain[n++] = (struct pickent){"/opt/agentos/lib/backends/base", "libggml-cpu", "CPU 后端"};
    chain[n].dir = NULL;

    for (int i = 0; chain[i].dir; i++) {
        if (dir_has_backend(chain[i].dir, chain[i].stem)) {
            snprintf(out, cap, "%s", chain[i].dir);
            snprintf(why, whycap, "%s", chain[i].tag);
            return out;
        }
    }
    snprintf(out, cap, "%s", "/opt/agentos/bin");
    snprintf(why, whycap, "%s", "随二进制目录");
    return out;
}

const char *hw_cpu_name(char *out, size_t cap)
{
    FILE *f = fopen("/proc/cpuinfo", "r");
    out[0] = 0;
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "model name", 10)) {
                char *c = strchr(line, ':');
                if (c) {
                    c++;
                    while (*c == ' ') c++;
                    size_t l = strlen(c);
                    while (l && (c[l-1] == '\n' || c[l-1] == ' ')) c[--l] = 0;
                    snprintf(out, cap, "%s", c);
                }
                break;
            }
        }
        fclose(f);
    }
    return out;
}
