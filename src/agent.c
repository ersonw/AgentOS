/* agent.c — 决策动作 ABI：解析 / 能力校验 / 分派
 *
 * 语法（定长、无 JSON、参数只能是整数或句柄号）：
 *     <VERB> <TOOL#> <ARG0> <ARG1> ;
 * 例：  EXEC 02 1024 256 ;
 *       SAY 00 你好，即将读取模型列表 ;
 * 模型永远无法输出可执行代码，只能选工具 + 传整数句柄。 */
#include "agentos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>

typedef struct {
    uint16_t id;
    const char *name;
    uint8_t cap;
} tool_t;

static const tool_t g_tools[] = {
    { 1, "fs.list",  CAP_FS_R },
    { 2, "fs.read",  CAP_FS_R },
    { 3, "fs.write", CAP_FS_W },
    { 5, "net.get",  CAP_NET  },
    { 7, "model.info", 0 },
    { 0, NULL, 0 }
};

static uint8_t verb_cap(uint8_t op, uint16_t tool)
{
    switch (op) {
        case OP_SAY:  return 0;
        case OP_OBS:  return CAP_FS_R;
        case OP_EXEC: {
            for (int i = 0; g_tools[i].name; i++)
                if (g_tools[i].id == tool) return g_tools[i].cap;
            return 0xFF;                 /* 未登记工具 → 无权限可言，一律拒 */
        }
        case OP_SPAWN: return CAP_SPAWN;
        case OP_KILL:  return CAP_SPAWN;
        case OP_WAIT:  return 0;
        case OP_MEMW:  return CAP_FS_W;
        case OP_MEMR:  return CAP_FS_R;
        case OP_HALT:  return CAP_HALT;
        default:       return 0xFF;
    }
}

int op_parse(const char *line, op_rec_t *op, char *args, size_t argcap)
{
    static const struct { const char *name; uint8_t op; } verbs[] = {
        {"SAY", OP_SAY}, {"OBS", OP_OBS}, {"EXEC", OP_EXEC}, {"SPAWN", OP_SPAWN},
        {"KILL", OP_KILL}, {"WAIT", OP_WAIT}, {"MEMW", OP_MEMW}, {"MEMR", OP_MEMR},
        {"HALT", OP_HALT}, {NULL, 0}
    };
    memset(op, 0, sizeof(*op));
    if (args && argcap) args[0] = 0;
    if (!line) return -1;

    /* 必须以 ';' 结尾 */
    const char *sem = strrchr(line, ';');
    if (!sem) return -2;

    char verb[8] = {0};
    unsigned tool = 0, a0 = 0, a1 = 0;
    int consumed = 0;
    if (sscanf(line, "%7s %u %u %u %n", verb, &tool, &a0, &a1, &consumed) < 4) {
        /* SAY 允许自由文本：重新解析 */
        if (sscanf(line, "%7s %u %n", verb, &tool, &consumed) != 2) return -3;
        a0 = a1 = 0;
    }

    uint8_t found = 0;
    for (int i = 0; verbs[i].name; i++)
        if (strcmp(verbs[i].name, verb) == 0) { found = verbs[i].op; break; }
    if (!found) return -4;

    op->op = found;
    op->tool_id = (uint16_t)tool;
    op->arg_off = (uint16_t)a0;
    op->arg_len = (uint16_t)a1;
    op->cap_req = verb_cap(found, op->tool_id);

    if (args && argcap) {
        const char *rest = line + consumed;
        size_t l = (size_t)(sem - rest);
        if (l >= argcap) l = argcap - 1;
        memcpy(args, rest, l);
        args[l] = 0;
        while (l && (args[l - 1] == ' ')) args[--l] = 0;
    }
    return 0;
}

int op_validate(const agent_t *a, const op_rec_t *op)
{
    if (op->cap_req == 0xFF) return -1;                 /* 未登记工具 */
    if (op->cap_req == 0) return 0;                     /* 无需能力 */
    return (a->cap_mask & op->cap_req) ? 0 : -2;        /* 缺能力位 */
}

int op_dispatch(agent_t *a, const op_rec_t *op, const char *args, char *obs, size_t obscap)
{
    (void)a;
    switch (op->op) {
        case OP_SAY:
            snprintf(obs, obscap, "%s", args ? args : "");
            return 0;
        case OP_EXEC:
            if (op->tool_id == 1) {                     /* fs.list */
                DIR *d = opendir("/models");
                if (!d) { snprintf(obs, obscap, "error: /models 不可读"); return -1; }
                int n = 0; size_t used = 0;
                struct dirent *e;
                obs[0] = 0;
                while ((e = readdir(d)) && n < 32) {
                    if (e->d_name[0] == '.') continue;
                    used += (size_t)snprintf(obs + used, obscap - used, "%s  ", e->d_name);
                    n++;
                }
                closedir(d);
                return n;
            }
            if (op->tool_id == 2) {                     /* fs.read */
                snprintf(obs, obscap, "handle=%u len=%u", op->arg_off, op->arg_len);
                return 0;
            }
            snprintf(obs, obscap, "error: tool %u 未实现", op->tool_id);
            return -1;
        case OP_HALT:
            snprintf(obs, obscap, "halt");
            return 0;
        default:
            snprintf(obs, obscap, "ok");
            return 0;
    }
}
