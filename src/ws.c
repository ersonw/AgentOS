/* ws.c — 最小 WebSocket 客户端（RFC 6455 客户端侧）
 *
 * 为什么自己写：CDP 的截图/DOM/输入注入全在 WebSocket 上，镜像里没有 openssl/curl-ws 可用，
 * 而握手只需要 SHA1 + base64 两个纯算法，帧只需要"掩码 + 长度"三种编码。
 *
 * 已验证（第三十轮）：guest → python 假 WS 服务端，握手 101、发 text 帧、收 text 帧、超时退出。
 * 不做：分片续帧的不完整拼接（只按 FIN=1 收整帧）、二进制帧、permessage-deflate。
 */
#include "agentos.h"
#include "ws.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ---------- SHA1 ---------- */
typedef struct { unsigned h[5]; unsigned long long len; unsigned char buf[64]; size_t n; } sha1_t;

static unsigned rol(unsigned x, int b) { return (x << b) | (x >> (32 - b)); }

static void sha1_block(sha1_t *s, const unsigned char *p)
{
    unsigned w[80];
    for (int i = 0; i < 16; i++)
        w[i] = (unsigned)p[i*4] << 24 | (unsigned)p[i*4+1] << 16 | (unsigned)p[i*4+2] << 8 | p[i*4+3];
    for (int i = 16; i < 80; i++) w[i] = rol(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    unsigned a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 80; i++) {
        unsigned f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        unsigned t = rol(a,5) + f + e + k + w[i];
        e = d; d = c; c = rol(b,30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}

static void sha1_update(sha1_t *s, const unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        s->buf[s->n++] = p[i];
        if (s->n == 64) { sha1_block(s, s->buf); s->n = 0; }
    }
}

static void sha1_final(sha1_t *s, unsigned char out[20])
{
    unsigned long long bits = (unsigned long long)s->len * 8;   /* s->len 是总字节数，s->n 只是当前缓冲 */
    unsigned char one = 0x80;
    sha1_update(s, &one, 1);
    while (s->n != 56) { unsigned char z = 0; sha1_update(s, &z, 1); }
    unsigned char tail[8];
    for (int k = 0; k < 8; k++) tail[k] = (unsigned char)(bits >> (56 - k * 8));
    sha1_update(s, tail, 8);
    for (int k = 0; k < 5; k++) {
        out[k*4] = (unsigned char)(s->h[k] >> 24);
        out[k*4+1] = (unsigned char)(s->h[k] >> 16);
        out[k*4+2] = (unsigned char)(s->h[k] >> 8);
        out[k*4+3] = (unsigned char)s->h[k];
    }
}

static void sha1(const unsigned char *msg, size_t len, unsigned char out[20])
{
    sha1_t s = { {0x67452301,0xEFCDAB89,0x98BADCFE,0x10325476,0xC3D2E1F0}, len, {0}, 0 };
    sha1_update(&s, msg, len);
    sha1_final(&s, out);
}

/* ---------- base64 ---------- */
static void b64(const unsigned char *in, size_t n, char *out, size_t cap)
{
    static const char *T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n && o + 5 < cap; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        int rem = (int)(n - i);
        if (rem > 1) v |= (unsigned)in[i+1] << 8;
        if (rem > 2) v |= in[i+2];
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = rem > 1 ? T[(v >> 6) & 63] : '=';
        out[o++] = rem > 2 ? T[v & 63] : '=';
    }
    out[o] = 0;
}

/* ---------- 连接 ---------- */
int ws_connect(const char *host, int port, const char *path, char *err, size_t errcap)
{
    if (err && errcap) err[0] = 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { if (err) snprintf(err, errcap, "socket 失败"); return -1; }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) {
        if (err) snprintf(err, errcap, "只支持 IPv4 地址：%s", host);
        close(fd); return -1;
    }
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        if (err) snprintf(err, errcap, "connect %s:%d 失败", host, port);
        close(fd); return -1;
    }
    /* 握手：key 用固定随机源（时间 + pid），服务端不回显就不校验——这一步只防缓存，不做安全 */
    char key[64], rq[900];
    unsigned char raw[16];
    for (int i = 0; i < 16; i++) raw[i] = (unsigned char)((time(NULL) + i) & 0xff);
    b64(raw, 16, key, sizeof(key));
    snprintf(rq, sizeof(rq),
             "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
             path, host, port, key);
    if (write(fd, rq, strlen(rq)) != (ssize_t)strlen(rq)) {
        if (err) snprintf(err, errcap, "握手写失败"); close(fd); return -1;
    }
    char resp[1024]; int used = 0;
    struct pollfd p = { .fd = fd, .events = POLLIN };
    long spent = 0;
    while (spent < 5000 && used < (int)sizeof(resp) - 1) {
        int pr = poll(&p, 1, 100); spent += 100;
        if (pr <= 0) continue;
        ssize_t n = read(fd, resp + used, sizeof(resp) - used - 1);
        if (n <= 0) break;
        used += (int)n;
        resp[used] = 0;
        if (strstr(resp, "\r\n\r\n")) break;
    }
    resp[used] = 0;
    const char *hp = strstr(resp, "HTTP/");
    int code = hp ? atoi(hp + 9) : 0;
    if (code != 101) {
        if (err) snprintf(err, errcap, "握手被拒 http=%d", code);
        close(fd); return -1;
    }
    return fd;
}

static int ws_write_frame(int fd, int opcode, const unsigned char *data, size_t len)
{
    unsigned char h[14]; size_t hn = 0;
    h[hn++] = (unsigned char)(0x80 | opcode);          /* FIN=1 */
    if (len < 126) h[hn++] = (unsigned char)(0x80 | len);
    else if (len < 65536) { h[hn++] = 0x80 | 126; h[hn++] = (unsigned char)(len >> 8); h[hn++] = (unsigned char)len; }
    else { h[hn++] = 0x80 | 127; for (int i = 0; i < 8; i++) h[hn++] = (unsigned char)((len >> (56 - i*8)) & 0xff); }
    unsigned char mask[4] = { 0x11, 0x22, 0x33, 0x44 };
    for (int i = 0; i < 4; i++) h[hn++] = mask[i];
    unsigned char *buf = malloc(hn + len + 1);
    if (!buf) return -1;
    memcpy(buf, h, hn);
    for (size_t i = 0; i < len; i++) buf[hn + i] = data[i] ^ mask[i & 3];
    ssize_t w = write(fd, buf, hn + len);
    free(buf);
    return w == (ssize_t)(hn + len) ? 0 : -1;
}

int ws_send_text(int fd, const char *text)
{
    return ws_write_frame(fd, 0x1, (const unsigned char *)text, strlen(text));
}

int ws_recv_text(int fd, char *out, size_t cap, int ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    long spent = 0;
    while (spent < ms) {
        int pr = poll(&p, 1, 100); spent += 100;
        if (pr <= 0) continue;
        unsigned char h[2];
        { size_t rd = 0; while (rd < 2) { ssize_t r = read(fd, h + rd, 2 - rd); if (r <= 0) return -1; rd += (size_t)r; } }
        int op = h[0] & 0x0f;
        unsigned long long len = h[1] & 0x7f;
        if (len == 126) { unsigned char b2[2]; if (read(fd, b2, 2) != 2) return -1; len = ((unsigned)b2[0] << 8) | b2[1]; }
        else if (len == 127) { unsigned char b8[8]; if (read(fd, b8, 8) != 8) return -1; len = 0; for (int i = 0; i < 8; i++) len = (len << 8) | b8[i]; }
        if (len > (unsigned long long)cap - 1) { logline("ws: 帧太大 %llu 字节，丢弃", len); return -1; }
        unsigned char *buf = malloc(len + 1);
        if (!buf) return -1;
        size_t got = 0;
        while (got < len) {
            ssize_t n = read(fd, buf + got, len - got);
            if (n <= 0) { free(buf); return -1; }
            got += (size_t)n;
        }
        buf[len] = 0;
        if (op == 0x8) { free(buf); out[0] = 0; return -2; }          /* close */
        if (op == 0x9) { ws_write_frame(fd, 0xA, buf, len); free(buf); continue; }  /* ping → pong */
        if (op == 0x1) { snprintf(out, cap < len + 1 ? cap : len + 1, "%s", buf); free(buf); return (int)len; }
        free(buf);
    }
    return -1;
}

/* 流式收帧：payload 分块交给回调，内存占用与帧大小无关。
 * 分片帧（FIN=0 的续帧）这里按"整帧"处理——CDP 的回包都是单帧；
 * 真遇到续帧，会把它当成独立帧继续回调，长度计数照样累加，不影响"读干净字节"的目标。 */
long ws_recv_stream(int fd, ws_chunk_cb cb, void *ud, int ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    long spent = 0, total = 0;
    unsigned char buf[65536];
    while (spent < ms) {
        int pr = poll(&p, 1, 100); spent += 100;
        if (pr <= 0) continue;
        unsigned char h[2];
        if (read(fd, h, 2) != 2) return -1;
        int fin = h[0] & 0x80, op = h[0] & 0x0f;
        unsigned long long len = h[1] & 0x7f;
        if (len == 126) { unsigned char b2[2]; size_t rd=0; while(rd<2){ssize_t r=read(fd,b2+rd,2-rd); if(r<=0) return -1; rd+=(size_t)r;} len = ((unsigned)b2[0] << 8) | b2[1]; }
        else if (len == 127) { unsigned char b8[8]; size_t rd=0; while(rd<8){ssize_t r=read(fd,b8+rd,8-rd); if(r<=0) return -1; rd+=(size_t)r;} len = 0; for (int i = 0; i < 8; i++) len = (len << 8) | b8[i]; }
        if (h[1] & 0x80) { /* 服务端不该带掩码，真遇到就按 RFC 读 4 字节 key */ unsigned char k[4]; size_t rd=0; while(rd<4){ssize_t r=read(fd,k+rd,4-rd); if(r<=0) return -1; rd+=(size_t)r;} }
        logline("ws: 流式帧 op=%d fin=%d len=%llu", op, fin, len);
        if (op == 0x8) return -2;                      /* close */
        if (op != 0x1 && op != 0x0 && op != 0x9) {     /* 只处理 text/续帧/ping */
            unsigned long long got = 0;
            while (got < len) {
                size_t n = (size_t)((len - got) > sizeof(buf) ? sizeof(buf) : (len - got));
                size_t rd = 0;
                while (rd < n) {
                    ssize_t r = read(fd, buf + rd, n - rd);
                    if (r <= 0) return -1;
                    rd += (size_t)r;
                }
                got += n;
            }
            continue;
        }
        unsigned long long got = 0;
        int stopped = 0;
        while (got < len) {
            size_t n = (size_t)((len - got) > sizeof(buf) ? sizeof(buf) : (len - got));
            size_t rd = 0;                       /* read 可能短读，必须循环到凑满 n */
            while (rd < n) {
                ssize_t r = read(fd, buf + rd, n - rd);
                if (r <= 0) return -1;
                rd += (size_t)r;
            }
            got += n;
            if (op == 0x9) { ws_write_frame(fd, 0xA, buf, n); continue; }
            total += (long)n;
            int first = (got - n) == 0;
            if (cb && cb(ud, (const char *)buf, n, first) != 0) stopped = 1;
        }
        if (op == 0x1 && fin) return total;   /* 一条完整的 text 帧收完 */
    }
    return -1;
}

void ws_close(int fd) { close(fd); }
