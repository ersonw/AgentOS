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
    /* 用编译器内建（gcc/clang 都支持），不依赖 /proc 的字段顺序 */
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx512f")) return HW_CPU_AVX512;
    if (__builtin_cpu_supports("avx2"))    return HW_CPU_AVX2;
    return HW_CPU_BASE;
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
const char *hw_pick_backend(char *out, size_t cap, char *why, size_t whycap)
{
    int gpu = hw_gpu_kind();
    int cpu = hw_cpu_tier();
    const char *dirs_cuda[] = { "/opt/agentos/lib/backends/cuda", NULL };
    const char *dirs_rocm[] = { "/opt/agentos/lib/backends/hip", NULL };
    const char *dirs_vk[]   = { "/opt/agentos/lib/backends/vulkan", NULL };
    const char *dirs_cpu[4];
    int nc = 0;
    if (cpu >= HW_CPU_AVX512) dirs_cpu[nc++] = "/opt/agentos/lib/backends/avx512";
    if (cpu >= HW_CPU_AVX2)   dirs_cpu[nc++] = "/opt/agentos/lib/backends/avx2";
    dirs_cpu[nc++] = "/opt/agentos/lib/backends/base";
    dirs_cpu[nc] = NULL;

    const char *const *cand = NULL;
    switch (gpu) {
    case HW_GPU_NVIDIA: cand = dirs_cuda; break;
    case HW_GPU_AMD:    cand = dirs_rocm; break;
    default:            cand = dirs_vk;   break;
    }
    /* 候选里第一个真实存在的目录就用它；但只有「后端库文件也在」才算数 */
    for (int pass = 0; pass < 2; pass++) {
        const char *const *list = pass == 0 ? cand : dirs_cpu;
        for (int i = 0; list[i]; i++) {
            char probe[256];
            snprintf(probe, sizeof(probe), "%s/libggml-cpu.so.1", list[i]);
            if (access(probe, R_OK) == 0) {
                snprintf(out, cap, "%s", list[i]);
                snprintf(why, whycap, "%s", pass == 0 ? "GPU 后端" : "CPU 后端");
                return out;
            }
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
