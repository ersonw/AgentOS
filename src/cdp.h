/* cdp.h — 浏览器 CDP（Chrome DevTools Protocol）控制，走 HTTP 端点 */
#ifndef AGENTOS_CDP_H
#define AGENTOS_CDP_H
#include <stddef.h>
int  cdp_set_port(int port);
int  cdp_alive(void);                       /* 有没有可连的浏览器 */
int  cdp_targets(char *out, size_t cap);    /* GET /json/list */
int  cdp_open(const char *url, char *out, size_t cap);   /* PUT /json/new?url= */
int  cdp_close(const char *id);             /* GET /json/close/<id> */
int  cdp_set_host(const char *h);           /* AGO_CDP_HOST：默认 127.0.0.1 */
int  cdp_eval(const char *expr, char *out, size_t cap);
int  cdp_shot(char *out, size_t cap);
int  cdp_type(const char *text, char *out, size_t cap);   /* WS: Input.insertText */
int  cdp_key(const char *name, char *out, size_t cap);    /* WS: Input.dispatchKeyEvent 按下+抬起 */
int  cdp_click(int x, int y, char *out, size_t cap);
int  cdp_batch(const char *script, char *out, size_t cap); /* 一串动作，同一 WS */      /* WS: Input.dispatchMouseEvent 点下+抬起 */      /* WS: Page.captureScreenshot → PNG 落盘 */  /* WS: Runtime.evaluate（走第一个标签页） */
int  cdp_page_ws(char *host, size_t hcap, int *port, char *path, size_t pcap);  /* 取第一个标签页的 webSocketDebuggerUrl */
#endif
