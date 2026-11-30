/* mcp_cdp_smoke.c — 宿主上的协议级冒烟：不用 QEMU 也能验 MCP 握手与 CDP HTTP 端点 */
#include "../src/agentos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (!strcmp(argv[1], "mcp")) {
        mcp_add("fake", argv[2]);
        char tools[2048] = "";
        int n = mcp_tools("fake", tools, sizeof(tools));
        printf("MCP tools n=%d [%s]\n", n, tools);
        char res[2048] = "";
        int rc = mcp_call("fake", "echo", "{\"text\":\"hi\"}", res, sizeof(res));
        printf("MCP call rc=%d res=%.200s\n", rc, res);
        return (n >= 2 && rc == 0) ? 0 : 1;
    }
    if (!strcmp(argv[1], "cdp")) {
        cdp_set_port(atoi(argv[2]));
        printf("cdp alive=%d\n", cdp_alive());
        char b[4096] = "";
        int rc = cdp_open(argv[3], b, sizeof(b));
        printf("cdp open rc=%d body=%.160s\n", rc, b);
        return rc == 0 ? 0 : 1;
    }
    return 2;
}
