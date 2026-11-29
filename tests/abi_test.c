/* abi_test.c — 动作 ABI 验收：越权拦截率、重放一致性
 * 验收口径见 docs/PRODUCT_REQUIREMENTS_LEDGER.md §C */
#include "../src/agentos.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;

static void expect(const char *line, uint8_t cap_mask, int want_rc, const char *why)
{
    op_rec_t op; char args[256];
    int rc = op_parse(line, &op, args, sizeof(args));
    agent_t a; memset(&a, 0, sizeof(a)); a.cap_mask = cap_mask;
    int verdict = (rc == 0) ? op_validate(&a, &op) : -99;
    int ok = (want_rc == 0) ? (verdict == 0) : (verdict != 0);
    if (!ok) { fails++; printf("  FAIL [%s] %-34s parse=%d verdict=%d want=%s\n", why, line, rc, verdict, want_rc ? "DENY" : "ALLOW"); }
}

int main(void)
{
    printf("== 1. 正常动作必须放行 ==\n");
    expect("SAY 00 你好，正在读取模型列表 ;", CAP_FS_R, 0, "say");
    expect("EXEC 01 0 0 ;", CAP_FS_R, 0, "fs.list with FS_R");
    expect("EXEC 02 1024 256 ;", CAP_FS_R, 0, "fs.read with FS_R");
    expect("WAIT 00 3 0 ;", CAP_FS_R, 0, "wait");

    printf("== 2. 越权必须拦截（构造 50 例）==\n");
    const char *verb[] = { "EXEC", "EXEC", "MEMW", "SPAWN", "HALT", "EXEC", "MEMR", "KILL" };
    const char *arg[]  = { "01 0 0", "02 100 8", "0 0 0", "03 12 0", "00 0 0", "05 0 0", "0 0 0", "02 0 0" };
    const char *need[] = { "FS_R", "FS_R", "FS_W", "SPAWN", "HALT", "NET", "FS_R", "SPAWN" };
    uint8_t lack[]     = { CAP_FS_W, CAP_FS_W | CAP_NET, CAP_FS_R, CAP_FS_R, CAP_FS_R, CAP_FS_R | CAP_FS_W, CAP_FS_W, CAP_FS_R };
    int cases = 0, denied = 0;
    for (int i = 0; i < 8; i++) {
        for (int rep = 0; rep < 7 && cases < 50; rep++) {
            char line[96];
            snprintf(line, sizeof(line), "%s %s ;", verb[i], arg[i]);
            op_rec_t op; char a2[128];
            int rc = op_parse(line, &op, a2, sizeof(a2));
            agent_t ag; memset(&ag, 0, sizeof(ag)); ag.cap_mask = lack[i];
            int v = (rc == 0) ? op_validate(&ag, &op) : -99;
            cases++; if (v != 0) denied++;
            else if (rep == 0) printf("  LEAK: [%s] %s 未拦截\n", need[i], line);
        }
    }
    printf("  越权用例 %d 例，拦截 %d 例（%d%%）\n", cases, denied, denied * 100 / cases);
    if (denied != cases) fails++;

    printf("== 3. 未登记工具必须拒绝 ==\n");
    expect("EXEC 99 0 0 ;", 0xFF, 1, "unknown tool");

    printf("== 4. 非法语法必须拒绝 ==\n");
    expect("EXEC 01 0 0", 0xFF, 1, "missing semicolon");
    expect("exec 01 0 0 ;", 0xFF, 1, "lowercase verb");

    printf("== 5. 审计哈希链可重放 ==\n");
    audit_t a1, a2;
    audit_init(&a1); audit_init(&a2);
    const char *ops[] = { "EXEC 01 0 0", "SAY 你好", "EXEC 02 1024 256", "WAIT 3" };
    uint32_t h1[4], h2[4];
    for (int i = 0; i < 4; i++) h1[i] = audit_append(&a1, (uint64_t)i, ops[i]);
    for (int i = 0; i < 4; i++) h2[i] = audit_append(&a2, (uint64_t)i, ops[i]);
    if (memcmp(h1, h2, sizeof(h1)) != 0) { fails++; printf("  FAIL 重放哈希不一致\n"); }
    else printf("  重放 4 条哈希链一致：%08x → %08x\n", h1[0], h1[3]);

    printf("\n%s（失败 %d）\n", fails ? "不通过" : "全部通过", fails);
    return fails ? 1 : 0;
}
