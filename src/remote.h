/* remote.h — 远端大模型平台（OpenAI 兼容 / Anthropic 直连），本机算不动时改走云端 */
#ifndef AGENTOS_REMOTE_H
#define AGENTOS_REMOTE_H
#include <stddef.h>

/* 配置：$AGO_SECRETS 或 /var/agent/secrets/providers.tsv
 * 每行 name<TAB>kind<TAB>base_url<TAB>model<TAB>keyfile（kind=openai|anthropic） */
int  remote_init(void);                       /* 读配置，确定当前后端；返回可用远端个数 */
int  remote_add(const char *name, const char *kind, const char *base, const char *model, const char *key);
int  remote_use(const char *name);            /* name 为 local 或某个已配置平台 */
const char *remote_current(void);             /* NULL 表示走本地引擎 */
const char *remote_model(void);                /* 当前远端平台的模型名（无则 NULL） */
int  remote_count(void);
int  remote_list(char *out, size_t cap);      /* 列出可用平台（含参数是否齐全） */
/* 走远端流式接口跑一轮；成功返回正文字节数 */
int  remote_ask(const char *prompt, int n_predict, char *out, size_t cap, long timeout_ms);
/* 最近一轮远端 API 的推理增量；没有返回空字符串，不归 NULL */
const char *remote_last_reasoning(void);
/* PID1 维护的完整历史对话；请求时作为上下文发给远端，避免每轮只看到当前问题 */
void remote_set_context(const char *ctx);
#endif
