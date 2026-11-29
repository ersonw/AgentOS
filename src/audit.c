/* audit.c — 审计哈希链（FNV-1a 64，环形 4096 条） */
#include "agentos.h"
#include <string.h>
#include <stdio.h>

uint32_t audit_hash(const char *s)
{
    /* FNV-1a 32 位，稳定且零依赖 */
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint32_t)(unsigned char)*s++; h *= 16777619u; }
    return h;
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
    return h;
}

/* 供重放校验使用：返回链尾 */
uint32_t audit_tail(const audit_t *a) { return a->chain; }
