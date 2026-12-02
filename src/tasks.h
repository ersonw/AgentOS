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
#define TASK_ST_INTERRUPTED 4   /* 第七十二轮：上次运行中被系统重启打断（不是失败，可直接 retry） */
#define TASK_ST_QUEUED 5        /* 第七十四轮：闸门满，还没 fork，等槽位空出自动开始 */

typedef struct {
    int  id;                 /* 递增编号，出现在 UI 与日志里 */
    pid_t pid;               /* 子 agent 进程 */
    int  state;              /* 0 运行中 / 1 成功 / 2 失败 */
    long t0, t1;             /* 起止（ms，CLOCK_MONOTONIC 由调用方给 ETICK 同源值） */
    int  bytes;
    char prompt[512];        /* 第七十五轮：跨重启/续跑要拿全文，127 字摘要重跑等于换了个问题 */
    char out[600];
    char model[320];         /* 第六十三轮：重试要能按原样再起一个子 agent */
    int  threads;
    long wait_ms;
    int  tries;              /* 第几次尝试（1 起），引擎换基线重试后 +1 */
    int  restart_req;        /* 子进程请求父进程重启引擎（父循环负责真正重启） */
    int  signo;              /* 取消/被信号杀掉时记录 */
    int  tools;              /* 第六十四轮：子 agent 内真实执行过的工具次数（读 meta.txt） */
} task_t;

/* 起一个子 agent；成功返回任务号（>0），失败返回负值 */
int  task_spawn(const char *prompt, const char *model, int threads, long wait_ms);
/* 非阻塞回收（主循环每轮调一次）；有新完成的任务时往历史里写一行 */
void task_poll(ui_state_t *s, fb_t *fb, text_t *tx, int have_font);
/* 生成列表文本（/tasks 用）；返回写入字节数 */
int  task_list(char *buf, size_t cap);
/* 注册表里登记过多少个任务（含已完成） */
int  task_count(void);
/* 正在跑的任务数 */
int  task_running(void);
/* 第七十四轮：并发闸门（同时在跑的子 agent 上限，默认 slots-1，留一槽给前台对话）。
 * AGO_TASK_MAX_PAR=N 可覆盖（0 = 关掉闸门）；排队中的任务在主循环里按闸门自动放行。 */
int  task_max_par(void);
int  task_kick_queue(ui_state_t *s);
/* 查某任务当前状态（-1 = 没有这个任务）；排队中的会在主循环里自动放行 */
int  task_state_of(int id);

/* 第六十三轮：取消 / 重试 / 注册表持久化 / 子进程侧的引擎重启请求
 * 子 agent 走到"变体装载超时→换基线"分支时不能自己 engine_stop（会杀掉父进程在用的引擎），
 * 改为写 restart.req，由父循环执行 engine_stop + engine_start 后再把原任务重起一次。 */
int  task_stop(int id, ui_state_t *s);      /* 0 成功，-1 没有这个任务，-2 已完成，-3 kill 失败 */
int  task_retry(int id, ui_state_t *s);     /* 把失败/取消的任务按原 prompt 再起一个，返回新 id 或负值 */
void task_save(void);                       /* 把注册表写 <base>/registry.txt（跨重启可读） */
int  task_dump_prev(char *buf, size_t cap); /* 上一次运行的注册表快照（重启后 /tasks 里可见） */
/* 第七十二轮：把 registry.txt 读回内存（state=0 记为中断，可直接 /task retry；prompt 取全文）。
 * 返回恢复条数。model/threads/wait_ms 是重启后新解析出来的引擎参数，续跑时沿用。 */
int  task_restore(ui_state_t *s, const char *model, int threads, long wait_ms);
/* 子进程侧：标记"我在子进程里"，engine 走重启分支时会改用写请求文件而不是 engine_stop */
extern int g_engine_in_child;
const char *task_child_reqpath(void);       /* 子进程里返回 <base>/tN/restart.req 的路径 */
int  task_child_write_req(void);            /* 写 restart.req；成功 0 */

/* 第九十六轮：把“agent 自身的斜杠命令”接进子 agent 的工具循环。
 * PID1 在进入交互前注册一个执行器；task_spawn fork 后子进程继承这个函数指针，
 * 于是子 agent 的 RUN: /version 和 RUN: /skill list 不再被当成 shell 命令而失败。 */
typedef int (*agent_cmd_exec_fn)(const char *cmd, char *out, size_t cap);
void task_set_cmd_exec(agent_cmd_exec_fn fn);

#endif
