/* mcp_stdio_smoke.c — 验证 mcp.tsv 旧 stdio 格式在 srv_t 扩展后仍可用 */
#include "../src/agentos.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <mcp-mock.sh>\n", argv[0]);
        return 2;
    }
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "sh %s", argv[1]);
    if (mcp_add("stdio_local", cmd) != 0) {
        fprintf(stderr, "mcp_add failed\n");
        return 2;
    }
    char tools[4096] = "";
    int n = mcp_tools("stdio_local", tools, sizeof(tools));
    printf("MCP-STDIO tools n=%d [%s]\n", n, tools);
    char res[4096] = "";
    int rc = mcp_call("stdio_local", "echo", "{\"text\":\"hi\"}", res, sizeof(res));
    printf("MCP-STDIO call rc=%d res=%.800s\n", rc, res);
    return (n >= 1 && rc == 0 && strstr(res, "mcp-echo-ok")) ? 0 : 1;
}
