/* engine.h — 推理引擎的进程/pty 封装（接口见 engine.c） */
#ifndef AGENTOS_ENGINE_H
#define AGENTOS_ENGINE_H
#include <sys/types.h>

typedef struct { int master; pid_t pid; } eng_proc_t;

int  engine_start(eng_proc_t *ep, const char *model, const char *prompt, int n_predict, int threads);
int  engine_read (eng_proc_t *ep, char *out, size_t cap);
int  engine_reap (eng_proc_t *ep);
int  engine_ask  (eng_proc_t *ep, const char *model, const char *prompt,
                  int n_predict, int threads, char *out, size_t cap, long timeout_ms);

extern int g_eng_status, g_eng_raw;
#endif
