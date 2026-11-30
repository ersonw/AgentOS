/* sched.h — 定时/#倒计时唤醒：让 OS 能"一直干活"，而不是只在有人按键时才动 */
#ifndef AGENTOS_SCHED_H
#define AGENTOS_SCHED_H
#include <stddef.h>

int  sched_init(void);                                   /* 读持久化任务表 */
int  sched_add_once(long secs, const char *prompt);      /* 倒计时唤醒（一次性） */
int  sched_add_every(long secs, const char *prompt);     /* 周期任务 */
/* 有到期任务就返回 1，并把要执行的 prompt 写进 out；内部已推进 next/删除一次性 */
int  sched_due(time_t now, char *out, size_t cap, long *kind_secs);
long sched_next_in(time_t now);                          /* 距下一任务多少秒，无任务 -1 */
int  sched_count(void);                                  /* 当前任务条数（诊断用） */
int  sched_list(char *out, size_t cap);
int  sched_del(int idx);                                 /* 删除第 idx 条（1 起） */
#endif
