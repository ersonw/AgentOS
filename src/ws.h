/* ws.h — 最小 WebSocket 客户端（RFC 6455，客户端一侧；只做 text 帧） */
#ifndef AGENTOS_WS_H
#define AGENTOS_WS_H
#include <stddef.h>
int  ws_connect(const char *host, int port, const char *path, char *err, size_t errcap);
int  ws_send_text(int fd, const char *text);
int  ws_recv_text(int fd, char *out, size_t cap, int ms);
/* 流式收一帧：不把整个 payload 放进内存，按 64KB 分块回调，适合 4K 截图那种几 MB 的 base64。
 * 返回 payload 字节数；cb 返回非 0 就提前中止（剩余数据仍会被读掉，连接保持可用）。 */
/* new_frame=1 表示这是新一帧的第一个分块，回调据此判断整帧要不要 */
typedef int (*ws_chunk_cb)(void *ud, const char *data, size_t n, int new_frame);
long ws_recv_stream(int fd, ws_chunk_cb cb, void *ud, int ms);
void ws_close(int fd);
#endif
