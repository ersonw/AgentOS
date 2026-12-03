/* mcp_http_live.c — 对真实 MCP Streamable HTTP 端点做一次只读验收
 * 用法：mcp_http_live <url> <keyfile> [tool] [args-json]
 * 不读 mcp.tsv、不写任何配置；key 只从 0600 文件读入。
 */
#include "../src/agentos.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <url> <keyfile> [tool] [args-json]\n", argv[0]);
        return 2;
    }
    char tools[4096] = "";
    int n = mcp_http_tools(argv[1], argv[2], tools, sizeof(tools));
    printf("MCP-LIVE tools n=%d [%s]\n", n, tools);
    if (n <= 0) return 1;
    if (argc < 4) return 0;
    char res[8192] = "";
    int rc = mcp_http_call(argv[1], argv[2], argv[3],
                           argc >= 5 ? argv[4] : "{}", res, sizeof(res));
    printf("MCP-LIVE call rc=%d res=%.6000s\n", rc, res);
    return rc == 0 ? 0 : 1;
}
