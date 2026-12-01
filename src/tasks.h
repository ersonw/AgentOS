/* tasks.h — 子 agent 任务注册表（第六十二轮）
 *
 * 目标：对话框不再被一次推理堵死。每条 "/task <自然语言>" 都 fork 一个独立子 agent 进程，
 * 子进程自己向已就绪的引擎发请求、把结果写进 /var/agent/tasks/t<id>/，
 * 父进程（PID1 的 UI 循环）只做 waitpid 回收 + 把结果贴回对话历史。
 */
#ifndef AGENTOS_TASKS_H
#define AGENTOS_TASKS_H
#include <sys/types.h>
#include "ui.h"

#define TASK_MAX 8

typedef struct {
    int  id;                 /* 递增编号，出现在 UI 与日志里 */
    pid_t pid;               /* 子 agent 进程 */
    int  state;              /* 0 运行中 / 1 成功 / 2 失败 */
    long t0, t1;             /* 起止（ms，CLOCK_MONOTONIC 由调用方给 ETICK 同源值） */
    int  bytes;
    char prompt[128];
    char out[600];
} task_t;

/* 起一个子 agent；成功返回任务号（>0），失败返回负值 */
int  task_spawn(const char *prompt, const char *model, int threads, long wait_ms);
/* 非阻塞回收（主循环每轮调一次）；有新完成的任务时往历史里写一行 */
void task_poll(ui_state_t *s, fb_t *fb, text_t *tx, int have_font);
/* 生成列表文本（/tasks 用）；返回写入字节数 */
int  task_list(char *buf, size_t cap);
/* 正在跑的任务数 */
int  task_running(void);
#endif
