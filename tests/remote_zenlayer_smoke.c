/* remote_zenlayer_smoke.c — AIG OpenAI 兼容 provider 路径冒烟 */
#include "../src/agentos.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <base_url> <key>\n", argv[0]);
        return 2;
    }
    if (remote_add("zenlayer", "openai", argv[1], "mock-model", argv[2]) != 0) {
        fprintf(stderr, "remote_add failed\n");
        return 2;
    }
    if (remote_use("zenlayer") != 0) {
        fprintf(stderr, "remote_use failed\n");
        return 2;
    }
    char out[1024] = "";
    int n = remote_ask("hello", 32, out, sizeof(out), 30000);
    printf("AIG provider n=%d out=[%s]\n", n, out);
    return (n > 0 && strstr(out, "AIG-ok")) ? 0 : 1;
}
