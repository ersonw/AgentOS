/* cdp.h — 浏览器 CDP（Chrome DevTools Protocol）控制，走 HTTP 端点 */
#ifndef AGENTOS_CDP_H
#define AGENTOS_CDP_H
#include <stddef.h>
int  cdp_set_port(int port);
int  cdp_alive(void);                       /* 有没有可连的浏览器 */
int  cdp_targets(char *out, size_t cap);    /* GET /json/list */
int  cdp_open(const char *url, char *out, size_t cap);   /* PUT /json/new?url= */
int  cdp_close(const char *id);             /* GET /json/close/<id> */
#endif
