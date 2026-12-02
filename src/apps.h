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

/* ---------- 技能注册表（第九十五轮） ----------
 * 目标：把所有可执行命令（内置斜杠命令、/opt/agentos/bin、/var/agent/apps/bin）
 * 都变成 agent 能看见的 skill；首次用到没有说明的命令时用 `--help` 探测并落盘，
 * 下次直接读 /var/agent/skills/<name>.md，不再重复探测。 */
const char *skills_root(void);
/* 给系统提示的紧凑清单（名字 + 一句规则），写进 out */
int  skills_catalog(char *out, size_t cap);
/* UI `/skill list` 用的逐条清单 */
int  skills_list(char *out, size_t cap);
/* UI `/skill show <name>`：读已落盘的 skill 说明 */
int  skills_show(const char *name, char *out, size_t cap);
/* `--help` 探测并写 skill；成功返回 0 */
int  skills_probe(const char *name, char *out, size_t cap);
/* agent 执行一条命令前：若首命令没有 skill，先探测它（失败不阻塞命令执行） */
int  skills_ensure(const char *cmd, char *out, size_t cap);
#endif
