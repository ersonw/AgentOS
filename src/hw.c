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

/* 变体库只认「本机 CPU 真的全都有」的那一套特性；少一个都不选，
 * 因为选错的代价是引擎起来就 SIGILL（见 hw_cpu_tier 里的注释）。
 * __builtin_cpu_supports() 只收字符串字面量（gcc 实测：传变量报
 * "parameter to builtin must be a string constant or literal"），所以只能写字面量。 */
#if defined(__x86_64__) || defined(__i386__)
#define SUP(s) (__builtin_cpu_supports(s) != 0)
#define ADD(f) do { if (SUP(#f) && n < cap) n += snprintf(out + n, cap - n, "%s%s", n ? "+" : "", #f); } while (0)
#endif

/* 把探测到的关键特性拼成一行，写进日志 —— 真机上出问题时能一眼看出为什么选了 base。 */
const char *hw_cpu_feat(char *out, size_t cap)
{
    out[0] = 0;
#if defined(__x86_64__) || defined(__i386__)
    __builtin_cpu_init();
    size_t n = 0;
    ADD(avx); ADD(avx2); ADD(fma); ADD(f16c);
    ADD(avx512f); ADD(avx512cd); ADD(avx512vl); ADD(avx512dq); ADD(avx512bw);
#undef ADD
#elif defined(__aarch64__)
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "Features", 8)) {
                char *c = strchr(line, ':');
                if (c) {
                    c++;
                    while (*c == ' ') c++;
                    size_t l = strlen(c);
                    while (l && (c[l-1] == '\n' || c[l-1] == ' ')) c[--l] = 0;
                    snprintf(out, cap, "%.*s", (int)(cap - 1), c);
                }
                break;
            }
        }
        fclose(f);
    }
#endif
    return out;
}

/* 变体目录里的库必须是「本机架构」的 ELF，否则 LD_LIBRARY_PATH 把 x86 的 .so
 * 塞给 arm64 的引擎，动态链接器会报 wrong ELF class / 或更糟：载入后立刻跑飞。
 * 只读 ELF 头 20 字节，不依赖 <elf.h>（交叉编译时好办）。 */
int hw_lib_arch_ok(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char h[20];
    size_t n = fread(h, 1, sizeof(h), f);
    fclose(f);
    if (n < 20 || h[0] != 0x7f || h[1] != 'E' || h[2] != 'L' || h[3] != 'F') return 1; /* 非 ELF 不拦 */
    /* e_machine 在 18..19 */
    unsigned short m = (unsigned short)(h[18] | (h[19] << 8));
#if defined(__x86_64__)
    return m == 62 /* EM_X86_64 */ || m == 3 /* EM_386 */;
#elif defined(__aarch64__)
    return m == 183 /* EM_AARCH64 */;
#else
    return 1;
#endif
}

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
    /* 不能只看一个位。avx512 变体的编译标志是
     *   -mavx512f -mavx512cd -mavx512vl -mavx512dq -mavx512bw
     * （llama.cpp ggml-cpu/CMakeLists.txt 378-382），objdump 里也确实有
     * vpermt2w/kmovd/vpternlogd 和 1429 处 %k 掩码寄存器 —— 这些都是 BW/VL/DQ 才有的。
     * 只测 avx512f 会在 Xeon Phi KNL/KNM 这类「只有 F/CD/ER/PF、没有 BW/VL/DQ」的
     * 机器上选中 avx512 变体，第一段向量代码就是 SIGILL（"Illegal instruction"）。
     * avx2 变体同理带着 -mfma -mf16c，所以三件套都要在。 */
    __builtin_cpu_init();
    if (SUP("avx512f") && SUP("avx512cd") && SUP("avx512vl") && SUP("avx512dq") && SUP("avx512bw"))
        return HW_CPU_AVX512;
    if (SUP("avx") && SUP("avx2") && SUP("fma") && SUP("f16c"))
        return HW_CPU_AVX2;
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
        if (access(p, R_OK) != 0) continue;
        /* 架构不符的库一律当"不存在"：宁可退到 base，也不要让链接器载入错架构的 .so */
        if (!hw_lib_arch_ok(p)) continue;
        return 1;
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
    /* 目录名必须和"真的编出来的变体"一致：x86 侧是 avx512/avx2，
     * arm64 侧 NEON 是所有 arm64 的基线（等于 base），有 SVE 才有独立变体 sve。
     * 之前 arm64 也走 avx512/avx2 的名字，加变体后就得靠目录名猜 —— 现在按架构分开。 */
#if defined(__aarch64__)
    if (cpu >= HW_CPU_AVX512) chain[n++] = (struct pickent){"/opt/agentos/lib/backends/sve",  "libggml-cpu", "CPU 后端"};
#else
    if (cpu >= HW_CPU_AVX512) chain[n++] = (struct pickent){"/opt/agentos/lib/backends/avx512", "libggml-cpu", "CPU 后端"};
    if (cpu >= HW_CPU_AVX2)   chain[n++] = (struct pickent){"/opt/agentos/lib/backends/avx2",   "libggml-cpu", "CPU 后端"};
#endif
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
            /* arm64 的 /proc/cpuinfo 没有 "model name"（那是 x86 的写法），
             * 只有 "Processor"（"0"）或 "model name" 在部分板子上存在。
             * 第五十七轮实测 arm64 日志一直是 hw cpu=""，就是只认这个键造成的。 */
            if (!strncmp(line, "model name", 10) || !strncmp(line, "Processor", 9)) {
                char *c = strchr(line, ':');
                if (c) {
                    c++;
                    while (*c == ' ') c++;
                    size_t l = strlen(c);
                    while (l && (c[l-1] == '\n' || c[l-1] == ' ')) c[--l] = 0;
                    snprintf(out, cap, "%s", c);
                }
                if (out[0] && strcmp(out, "0")) break;   /* arm64 的 Processor: 0，不是名字 */
            }
        }
        fclose(f);
    }
#ifdef __aarch64__
    if (!out[0]) {          /* 设备树里的 model 是真型号（Raspberry Pi 4 Model B 之类） */
        FILE *d = fopen("/proc/device-tree/model", "r");
        if (d) {
            char b[256] = {0};
            size_t n = fread(b, 1, sizeof(b) - 1, d);
            fclose(d); (void)n;
            size_t l = strlen(b);
            while (l && (b[l-1] == '\n' || b[l-1] == ' ' || b[l-1] == '\0')) b[--l] = 0;
            if (b[0]) snprintf(out, cap, "%s", b);
        }
    }
    if (!out[0]) {
        /* 最后按 "CPU implementer/part" 拼一个能区分机器的名字，别留空 */
        unsigned impl = 0, part = 0; int have = 0;
        FILE *g = fopen("/proc/cpuinfo", "r");
        if (g) { char l2[256];
            while (fgets(l2, sizeof(l2), g)) {
                if (!strncmp(l2, "CPU implementer", 15)) { sscanf(strchr(l2, ':') ? strchr(l2, ':') + 1 : "", "%x", &impl); have |= 1; }
                else if (!strncmp(l2, "CPU part", 8))      { sscanf(strchr(l2, ':') ? strchr(l2, ':') + 1 : "", "%x", &part); have |= 2; }
                if (have == 3) break;
            }
            fclose(g);
        }
        if (have == 3) snprintf(out, cap, "ARM64 (implementer 0x%x part 0x%x)", impl, part);
        else snprintf(out, cap, "ARM64 (型号未知)");
    }
#endif
    return out;
}
