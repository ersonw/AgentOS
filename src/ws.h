/* ws.h — 最小 WebSocket 客户端（RFC 6455，客户端一侧；只做 text 帧） */
#ifndef AGENTOS_WS_H
#define AGENTOS_WS_H
#include <stddef.h>
int  ws_connect(const char *host, int port, const char *path, char *err, size_t errcap);
int  ws_send_text(int fd, const char *text);
int  ws_recv_text(int fd, char *out, size_t cap, int ms);
void ws_close(int fd);
#endif
