/* engine.h — 推理引擎（llama-server over loopback HTTP）接口 */
#ifndef AGENTOS_ENGINE_H
#define AGENTOS_ENGINE_H
#include <sys/types.h>
#include <stddef.h>

typedef struct { int master; pid_t pid; } eng_proc_t;

/* 拉起/复用本地引擎服务；成功返回 0 */
int  engine_start(eng_proc_t *ep, const char *model, int threads, long timeout_ms);
/* 一轮问答；返回正文字节数（0 表示失败，out 里带错误说明） */
int  engine_ask  (eng_proc_t *ep, const char *model, const char *prompt,
                  int n_predict, int threads, char *out, size_t cap, long timeout_ms);
int  engine_read (eng_proc_t *ep, char *out, size_t cap);
int  engine_reap (eng_proc_t *ep);
/* 停掉当前引擎进程（换模型时必须真停，端口在跑直接复用会一直用旧模型） */
int  engine_stop (eng_proc_t *ep);
/* 让引擎日志走调用方的日志通道（真机上 PID1 的 stderr 不可见，日志会凭空消失） */
void engine_set_logger(void (*fn)(const char *));

/* 第六十三轮：把 GGML_BACKEND_PATH 强制切到 CPU 基线（父进程代为重启时用） */
int  engine_force_base_cpu(void);

extern int g_eng_status, g_eng_raw;
#endif
