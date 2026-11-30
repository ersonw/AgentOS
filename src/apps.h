/* apps.h — 应用/技能扩展：把网络上的东西拉进系统并可用 */
#ifndef AGENTOS_APPS_H
#define AGENTOS_APPS_H
#include <stddef.h>

/* 落点：$AGO_APPS（默认 /var/agent/apps），不可写时退 /tmp/apps */
const char *apps_root(void);
int  apps_ensure(void);
/* owner/repo 或完整 URL → 下 GitHub 源码 tarball 并解包；返回解出的目录（写进 out） */
int  apps_git(const char *spec, char *out, size_t cap);
/* GitHub release 最新版资产：asset_hint 为空则按本机架构挑；返回落点 */
int  apps_gh(const char *spec, const char *asset_hint, char *out, size_t cap);
/* 列出已装应用（追加到 out 文本里） */
int  apps_list(char *out, size_t cap);
#endif
