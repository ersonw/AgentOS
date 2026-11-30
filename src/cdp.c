/* cdp.c — 用 Chromium 的 --remote-debugging-port 控制浏览器
 *
 * 只用 HTTP 部分（/json/list、/json/new、/json/close）：不用引 WebSocket 客户端库，
 * 也能"打开页面、列出标签、关掉标签"，这是最常用的三件事。
 * 深入的 DOM/截图/输入（Page.captureScreenshot、Input.dispatchKeyEvent）需要 WS，
 * 留给后续（账本里已记为未完成项，不假装已经能做）。
 */
#include "agentos.h"
#include "cdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>

static int g_port = 9222;

int cdp_set_port(int port) { if (port > 0 && port < 65536) g_port = port; return 0; }

/* 最小 HTTP 客户端：支持 GET / PUT，读回 body */
static int req(const char *method, const char *path, char *body, size_t cap)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)g_port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { close(fd); return -1; }
    char rq[800];
    snprintf(rq, sizeof(rq), "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: 0\r\n\r\n",
             method, path);
    if (write(fd, rq, strlen(rq)) != (ssize_t)strlen(rq)) { close(fd); return -1; }
    /* 读全部响应，跳过头 */
    char raw[16384]; int used = 0;
    struct pollfd p = { .fd = fd, .events = POLLIN };
    long spent = 0;
    while (spent < 8000) {
        int pr = poll(&p, 1, 100); spent += 100;
        if (pr <= 0) continue;
        ssize_t n = read(fd, raw + used, sizeof(raw) - used - 1);
        if (n <= 0) break;
        used += (int)n;
        if (used > (int)sizeof(raw) - 2) break;
    }
    close(fd);
    raw[used] = 0;
    /* 别写死 HTTP/1.1：python/其它调试端口有的是 HTTP/1.0，sscanf 匹配失败会静默返回 0 */
    int code = 0;
    { const char *hp = strstr(raw, "HTTP/");
      if (hp) { const char *sp = strchr(hp, ' ');
        if (sp) code = atoi(sp + 1); } }
    char *b = strstr(raw, "\r\n\r\n");
    if (b) { b += 4; snprintf(body, cap, "%s", b); }
    else body[0] = 0;
    return code;
}

int cdp_alive(void)
{
    char b[256];
    int code = req("GET", "/json/version", b, sizeof(b));
    if (code == 200) logline("cdp: 浏览器在线 %s", b[0] ? b : "");
    return code == 200;
}

int cdp_targets(char *out, size_t cap)
{
    int code = req("GET", "/json/list", out, cap);
    logline("cdp: /json/list http=%d", code);
    return code == 200 ? 0 : -1;
}

int cdp_open(const char *url, char *out, size_t cap)
{
    char path[700];
    snprintf(path, sizeof(path), "/json/new?%s", url);
    int code = req("PUT", path, out, cap);
    logline("cdp: 打开 %s http=%d", url, code);
    return code == 200 ? 0 : -1;
}

int cdp_close(const char *id)
{
    char path[300], body[256];
    snprintf(path, sizeof(path), "/json/close/%s", id);
    int code = req("GET", path, body, sizeof(body));
    logline("cdp: 关闭 %s http=%d", id, code);
    return code == 200 ? 0 : -1;
}
