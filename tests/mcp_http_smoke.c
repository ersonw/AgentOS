/* mcp_http_smoke.c — 远程 MCP（Streamable HTTP）协议冒烟 */
#include "../src/agentos.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <url> [token]\n", argv[0]);
        return 2;
    }
    if (mcp_add_http("httpmock", argv[1], argc >= 3 ? argv[2] : NULL) != 0) {
        fprintf(stderr, "mcp_add_http failed\n");
        return 2;
    }
    char tools[4096] = "";
    int n = mcp_tools("httpmock", tools, sizeof(tools));
    printf("MCP-HTTP tools n=%d [%s]\n", n, tools);
    char res[4096] = "";
    int rc = mcp_call("httpmock", "echo", "{\"text\":\"hi\"}", res, sizeof(res));
    printf("MCP-HTTP call rc=%d res=%.800s\n", rc, res);
    return (n >= 2 && rc == 0 && strstr(res, "mcp-http-echo-ok")) ? 0 : 1;
}
