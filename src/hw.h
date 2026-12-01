/* hw.h — 硬件探测与后端选择（实现见 hw.c） */
#ifndef AGENTOS_HW_H
#define AGENTOS_HW_H
#include <stddef.h>

enum { HW_CPU_BASE = 1, HW_CPU_AVX2 = 2, HW_CPU_AVX512 = 3 };
enum { HW_GPU_NONE = 0, HW_GPU_NVIDIA, HW_GPU_AMD, HW_GPU_INTEL, HW_GPU_DRM };

int hw_cpu_tier(void);
const char *hw_cpu_feat(char *out, size_t cap);
int hw_lib_arch_ok(const char *path);
int hw_gpu_kind(void);
const char *hw_pick_backend(char *out, size_t cap, char *why, size_t whycap);
const char *hw_cpu_name(char *out, size_t cap);

#endif
