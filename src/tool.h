/* tool.h — 可重入的 shell 工具调用（第六十四轮）
 *
 * 之前 "/sh" 只在 UI 线程里 popen()：子 agent 想自己跑命令没有任何入口，
 * 而且 popen 用的是父进程的 stdio/信号环境，隔一层 fork 不可靠。
 * 这里把它抽成"任何线程/子进程都能调"的一次性执行器：
 *   - fork + 自己 exec /bin/sh -c，stdout/stderr 合到一根管道；
 *   - 有超时（默认 20 s），到点 SIGKILL 整组，不会把子 agent 挂死；
 *   - 输出有上限（cap），超出截断并标记 truncated，避免子 agent 把几百 MB 灌进内存。
 */
#ifndef AGENTOS_TOOL_H
#define AGENTOS_TOOL_H
#include <sys/types.h>

typedef struct {
    int   rc;         /* shell 退出码；-1 = 起不来，-2 = 超时被杀，-3 = 其他错误 */
    size_t bytes;     /* 实际写进 out 的字节数（截断前） */
    int   truncated;  /* 1 = 输出超过 cap 被截断 */
    long  ms;         /* 墙钟耗时 */
    pid_t pid;
} tool_result_t;

/* 执行 cmd（sh -c），结果写 out[0..cap)。返回 &res（内部静态变量，供调用方打印）；
 * 不要在多线程里同时调（单进程单次执行足够；子 agent 各自在独立进程里）。 */
tool_result_t *tool_sh(const char *cmd, char *out, size_t cap, long timeout_ms);

/* 第九十六轮：主对话与子 agent 共用同一套 RUN 解析。
 * 从模型回复里收集独立成行的 "RUN: <命令>"（一次最多 max 条，去重），返回条数。
 * 这样“模型要工具”只有一个口径，不会主对话能跑、子 agent 又退回旧实现。 */
int tool_collect_runs(const char *ans, char cmd[][300], int max);

/* 把命令里出现的 bad 字符（\n \t）压成空格，便于写进 meta/registry 单行字段 */
void tool_line(char *s);

#endif
