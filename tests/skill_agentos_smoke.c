/* skill_agentos_smoke.c — 验证 agentos 命令总览能从 .md 落到 skill 目录 */
#include "../src/agentos.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
    char out[1024] = "";
    int rc = skills_probe("agentos", out, sizeof(out));
    printf("PROBE rc=%d out=%s\n", rc, out);
    if (rc != 0) return 1;
    char body[8192] = "";
    if (skills_show("agentos", body, sizeof(body)) != 0) return 2;
    printf("SHOW bytes=%zu has_mcp=%d has_provider=%d\n",
           strlen(body), strstr(body, "/mcp call") != NULL,
           strstr(body, "/provider zenlayer") != NULL);
    return strstr(body, "/mcp call") && strstr(body, "/provider zenlayer") ? 0 : 3;
}
