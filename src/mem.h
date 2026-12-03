/* mem.h — 长期记忆（跨会话摘要 + 关键词回忆）与上下文压缩 */
#ifndef AGENTOS_MEM_H
#define AGENTOS_MEM_H
#include <stddef.h>
struct ui_state_s;
int  mem_init(void);                      /* 读记忆文件（不存在则建） */
int  mem_add(const char *summary);        /* 追加一条记忆（带时间戳） */
int  mem_list(char *out, size_t cap, int limit);
int  mem_search(const char *kw, char *out, size_t cap);
/* 把与当前问题相关的长期记忆拼成一段可注入 provider 的上下文；没有记忆返回空串。 */
int  mem_context(const char *query, char *out, size_t cap);
/* 上下文压缩：历史超过 keep 行就把最早的那批压成一条记忆并从窗口里移除。
 * 返回压掉的行数；0 表示未触发。 */
int  ctx_compress(unsigned char *hist_base, int maxline, int textsz, int *n, int keep);
int  mem_count(void);
#endif
