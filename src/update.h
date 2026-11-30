/* update.h — 版本查询与从 GitHub Release 手动升级系统 */
#ifndef AGENTOS_UPDATE_H
#define AGENTOS_UPDATE_H
#include <stddef.h>

/* 版本描述：优先读 /opt/agentos/VERSION（构建时写入），否则用编译期宏 */
int  ago_version(char *out, size_t cap);
/* 查 GitHub 最新 release 与当前版本比较；写人类可读摘要 */
int  update_check(char *out, size_t cap);
/* 下载 release 里的根文件系统资产并写到当前 squashfs 根分区；0=已写入 */
int  update_apply(char *out, size_t cap);
#endif
