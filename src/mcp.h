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
#endif
