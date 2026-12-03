/* mcp_zenlayer_config_smoke.c — 走产品配置路径：add-zenlayer 落盘 → tools → call
 * 密钥从 0600 文件读，不把 token 放进 argv；测试后由外层清理 mcp.tsv/key。
 */
#include "../src/agentos.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <tenant> <keyfile>\n", argv[0]);
        return 2;
    }
    char key[512] = "";
    FILE *f = fopen(argv[2], "r");
    if (!f || !fgets(key, sizeof(key), f)) {
        fprintf(stderr, "read key failed\n");
        return 2;
    }
    fclose(f);
    key[strcspn(key, "\r\n")] = 0;

    int add = mcp_add_zenlayer("zglive", argv[1], "zhipu", key);
    printf("MCP-ZG add rc=%d\n", add);
    if (add != 0) return 2;
    char list[2048] = "";
    mcp_list(list, sizeof(list));
    printf("MCP-ZG list: %.800s\n", list);
    char tools[4096] = "";
    int n = mcp_tools("zglive", tools, sizeof(tools));
    printf("MCP-ZG tools n=%d [%s]\n", n, tools);
    if (n <= 0) return 1;
    char res[8192] = "";
    int rc = mcp_call("zglive", "WebSearch",
                      "{\"search_query\":\"人工智能\",\"search_engine\":\"search_std\",\"count\":3}",
                      res, sizeof(res));
    printf("MCP-ZG call rc=%d res=%.3000s\n", rc, res);
    return rc == 0 && strstr(res, "\"content\"") ? 0 : 1;
}
