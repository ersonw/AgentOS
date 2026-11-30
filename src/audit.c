/* audit.c — 审计哈希链（FNV-1a 64，环形 4096 条） */
#include "agentos.h"
#include <string.h>
#include <stdio.h>
#include <unistd.h>

uint32_t audit_hash(const char *s)
{
    /* FNV-1a 32 位，稳定且零依赖 */
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint32_t)(unsigned char)*s++; h *= 16777619u; }
    return h;
}

static FILE *g_sink = NULL;

/* 把哈希链同时写到 /var/agent/audit.log（数据分区上，重启后还在）。
 * 打不开就返回 -1，调用方照旧只在内存里记——审计不能因为磁盘问题把系统卡死。 */
int audit_open_log(const char *path)
{
    if (g_sink) { fclose(g_sink); g_sink = NULL; }
    g_sink = fopen(path, "a");
    if (!g_sink) return -1;
    fprintf(g_sink, "# session pid=%d\n", (int)getpid());
    fflush(g_sink);
    return 0;
}

void audit_init(audit_t *a) { memset(a, 0, sizeof(*a)); a->chain = 0x811C9DC5u; }

uint32_t audit_append(audit_t *a, uint64_t tick, const char *op)
{
    char buf[288];
    snprintf(buf, sizeof(buf), "%08x|%s", a->chain, op);
    uint32_t h = audit_hash(buf);
    uint32_t slot = a->head % 4096;
    a->ring[slot].tick = tick;
    a->ring[slot].op_hash = h;
    a->ring[slot].prev = a->chain;
    a->head++;
    a->chain = h;
    if (g_sink) {
        fprintf(g_sink, "%llu|%08x|%08x|%08x|%s\n",
                (unsigned long long)tick, a->head, a->ring[slot].prev, h, op);
        fflush(g_sink);
        fsync(fileno(g_sink));      /* 掉电/被 kill -9 时也能留下已审计的记录 */
    }
    return h;
}

/* 供重放校验使用：返回链尾 */
uint32_t audit_tail(const audit_t *a) { return a->chain; }
