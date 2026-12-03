/* engine.h — 推理引擎（llama-server over loopback HTTP）接口 */
#ifndef AGENTOS_ENGINE_H
#define AGENTOS_ENGINE_H
#include <sys/types.h>
#include <stddef.h>

typedef struct { int master; pid_t pid; } eng_proc_t;

/* 拉起/复用本地引擎服务；成功返回 0 */
int  engine_start(eng_proc_t *ep, const char *model, int threads, long timeout_ms);
/* 第六十七轮：装载过程可轮询（Ctrl+C 能取消正在装载的引擎）。
 * 老调用点继续用 engine_start（它是 begin + 阻塞 poll 的包装，行为不变）。 */
enum { ENG_LD_NONE = 0, ENG_LD_WAIT_OWNER, ENG_LD_WAIT_PORT, ENG_LD_OK, ENG_LD_FAIL };
typedef struct {
    int   state;
    pid_t pid;                     /* 自己 fork 的 llama-server；<=0 表示没 fork（复用/等待） */
    int   owner;                   /* 正在装配的"别人"的引擎 pid（只等不杀） */
    long  t0, deadline, next_note;
    long  timeout_ms;
    int   threads;
    int   rc;                      /* 完成后的结果：0 成功，-1 起不来，-2 被取消 */
    char  model[320];
} eng_load_t;
int  engine_load_begin(eng_load_t *L, const char *model, int threads, long timeout_ms);
int  engine_load_poll (eng_load_t *L);   /* 1=已结束（看 L->rc） 0=还在装 */
void engine_load_cancel(eng_load_t *L);  /* SIGTERM→2s→SIGKILL 自己 fork 的引擎 */
/* 一轮问答；返回正文字节数（0 表示失败，out 里带错误说明） */
int  engine_ask  (eng_proc_t *ep, const char *model, const char *prompt,
                  int n_predict, int threads, char *out, size_t cap, long timeout_ms);
/* 最近一轮远端 provider 的推理增量；本地引擎返回空字符串 */
const char *engine_last_reasoning(void);
/* 把完整历史对话交给远端 provider；本地引擎不使用 */
void engine_set_context(const char *ctx);
int  engine_read (eng_proc_t *ep, char *out, size_t cap);
/* 第六十六轮：可被中断的一轮问答。
 * PID1 里原来直接调 engine_ask，整个 UI 线程跟着 HTTP 请求一起等 20~120 s，Ctrl+C 什么都拦不住。
 * 改成 fork 一个子进程去问：父进程照常收键盘（Ctrl+C 就 kill 这个子进程，socket 一断
 * llama-server 那边会自己放弃这一轮生成），答复落在文件里，poll 到子进程退出再读。 */
typedef struct { pid_t pid; long t0; char outpath[96]; char thinkpath[128];
                 char livepath[128];             /* 远端推理增量落盘，UI 轮询它做增量显示 */
                 char liveanswer[128];           /* 远端正文回答增量落盘，UI 逐段显示 */
                 long ctx_tokens; double pps;   /* 第八十八轮：结束时引擎自报的上下文占用与吞吐 */ } ask_job_t;
int  engine_ask_start(eng_proc_t *ep, const char *model, const char *prompt,
                      int n_predict, int threads, ask_job_t *job, long timeout_ms);
int  engine_ask_poll (ask_job_t *job, char *out, size_t cap);   /* 1=完成 0=还在跑 -1=起不来 */
int  engine_ask_take_reasoning(ask_job_t *job, char *out, size_t cap); /* 1=有推理文本，0=无 */
void engine_ask_cancel(ask_job_t *job);                         /* SIGKILL 子进程并清临时文件 */
int  engine_reap (eng_proc_t *ep);
/* 停掉当前引擎进程（换模型时必须真停，端口在跑直接复用会一直用旧模型） */
int  engine_stop (eng_proc_t *ep);
/* 让引擎日志走调用方的日志通道（真机上 PID1 的 stderr 不可见，日志会凭空消失） */
void engine_set_logger(void (*fn)(const char *));

/* 第六十三轮：把 GGML_BACKEND_PATH 强制切到 CPU 基线（父进程代为重启时用） */
int  engine_slots_effective(void);
/* 第八十八轮：状态栏要显示真实数字 —— 引擎实际开的单路上下文长度 */
int  engine_ctx_total(void);   /* 引擎实际并发路数（按内存/核数算，AGO_ENGINE_SLOTS 可覆盖） */
int  engine_force_base_cpu(void);

extern int g_eng_status, g_eng_raw;
#endif
