/* log.c — 时间戳日志（init 与 input 共用，所以从 init.c 抽出来） */
#include "agentos.h"
#include <stdio.h>
#include <stdarg.h>
#include <time.h>

/* 墙钟毫秒：clock() 只算 CPU 时间，等引擎时几乎不动，measured 会谎报 1ms */
uint64_t ETICK(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    static uint64_t base;              /* 用启动时刻做 0 点，日志更像人话 */
    if (!base) base = now;
    return now - base;
}

void logline(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    printf("[agent-init %6llu ms] ", (unsigned long long)ETICK());
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}
