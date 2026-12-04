/* mcp.h — MCP（Model Context Protocol）客户端：stdio + JSON-RPC 2.0（换行分隔） */
#ifndef AGENTOS_MCP_H
#define AGENTOS_MCP_H
#include <stddef.h>
int  mcp_init(void);
int  mcp_add(const char *name, const char *cmd);
int  mcp_list(char *out, size_t cap);
/* 连一次服务端，列出 tools（名字写进 out）；返回工具数，-1 失败 */
int  mcp_tools(const char *name, char *out, size_t cap);
/* 调一个工具；args_json 为 JSON 对象字符串 */
int  mcp_call(const char *name, const char *tool, const char *args_json, char *out, size_t cap);

/* 远程 MCP（Streamable HTTP）传输；keyfile 为空表示不带 Authorization */
int  mcp_http_tools(const char *url, const char *keyfile, char *out, size_t cap);
int  mcp_http_call(const char *url, const char *keyfile, const char *tool,
                   const char *args_json, char *out, size_t cap);
/* 添加 HTTP MCP 服务端；token 可选：为空时匿名访问，非空才落 0600 keyfile，mcp.tsv 只存路径 */
int  mcp_add_http(const char *name, const char *url, const char *token);
/* 按 Zenlayer MCPG 的 {tenant}/{provider}/mcp 规则拼 URL 并添加 */
int  mcp_add_zenlayer(const char *name, const char *tenant, const char *provider, const char *token);
#endif
