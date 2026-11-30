#!/usr/bin/env python3
"""mock-cdp.py —— 假 CDP 端点（HTTP /json/list + WebSocket /devtools/page/mock），用来端到端验 /cdp。

用法：python3 scripts/mock-cdp.py [端口=8100] [guest 看到的宿主机地址=127.0.0.1]
  QEMU slirp 里宿主机是 10.0.2.2：python3 scripts/mock-cdp.py 8100 10.0.2.2
guest 侧：AGO_CDP_HOST=10.0.2.2 AGO_CDP_PORT=8100，然后 `/cdp eval 1+1`
它把 Runtime.evaluate 的回复写成 {"id":1,"result":{...,"value":"2"}}，握手/收发的原话落在 /tmp/mock_cdp_ws.txt。
（自己写 WS 而不是用库，是为了验的就是我们那条 C 客户端：握手 SHA1+base64、掩码帧、id 匹配。）
"""
import base64, hashlib, json, socket, struct, threading

import sys
SHOT_B64 = open("/tmp/shotb64.txt").read().strip() if __import__("os").path.exists("/tmp/shotb64.txt") else ""
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8100
HOST_ADDR = sys.argv[2] if len(sys.argv) > 2 else "127.0.0.1"
PAGE = "ws://%s:%d/devtools/page/mock" % (HOST_ADDR, PORT)

def read_headers(c):
    data = b""
    while b"\r\n\r\n" not in data:
        d = c.recv(4096)
        if not d: return None
        data += d
    head, _, rest = data.partition(b"\r\n\r\n")
    lines = head.decode("utf-8", "replace").split("\r\n")
    return lines, rest

def send_frame(c, payload):
    b = payload.encode()
    c.sendall(b"\x81" + (bytes([len(b)]) if len(b) < 126 else b"\x7e" + struct.pack(">H", len(b))) + b)

def handle(c):
    try:
        hs = read_headers(c)
        if not hs: return
        lines, rest = hs
        path = lines[0].split()[1]
        if "Upgrade: websocket" in "\n".join(lines) or "upgrade: websocket" in "\n".join(lines).lower():
            key = [l.split(":",1)[1].strip() for l in lines if l.lower().startswith("sec-websocket-key")][0]
            acc = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
            c.sendall(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: %s\r\n\r\n" % acc).encode())
            open("/tmp/mock_cdp_ws.txt","a").write("handshake ok path=%s\n" % path)
            rest_buf = rest
            while True:
                # 读一帧（客户端必带掩码）
                need = 2
                while len(rest_buf) < 2:
                    d = c.recv(2 - len(rest_buf))
                    if not d: return
                    rest_buf += d
                b0, b1 = rest_buf[0], rest_buf[1]
                ln, off = b1 & 0x7f, 2
                if ln == 126:
                    while len(rest_buf) < 4:
                        rest_buf += c.recv(4 - len(rest_buf))
                    ln = struct.unpack(">H", rest_buf[2:4])[0]; off = 4
                mask = b""
                if b1 & 0x80:
                    while len(rest_buf) < off + 4:
                        rest_buf += c.recv(off + 4 - len(rest_buf))
                    mask = rest_buf[off:off+4]; off += 4
                while len(rest_buf) < off + ln:
                    d = c.recv(off + ln - len(rest_buf))
                    if not d: return
                    rest_buf += d
                payload = bytes(x ^ mask[i % 4] for i, x in enumerate(rest_buf[off:off+ln])) if mask else rest_buf[off:off+ln]
                rest_buf = rest_buf[off+ln:]
                op = b0 & 0x0f
                if op == 0x8:
                    c.sendall(b"\x88\x02\x03\xe8"); return
                if op == 0x9:
                    continue
                try:
                    msg = json.loads(payload.decode())
                except Exception:
                    continue
                open("/tmp/mock_cdp_ws.txt","a").write("recv %s\n" % json.dumps(msg, ensure_ascii=False))
                if str(msg.get("method","")).startswith("Input."):
                    r = {"id": msg.get("id"), "result": {}}
                    send_frame(c, json.dumps(r))
                elif msg.get("method") == "Page.captureScreenshot":
                    r = {"id": msg.get("id"), "result": {"data": SHOT_B64}}
                    send_frame(c, json.dumps(r))
                elif msg.get("method") == "Runtime.evaluate":
                    r = {"id": msg.get("id"), "result": {"result": {"type": "string", "value": "2", "description": "2"}}}
                    send_frame(c, json.dumps(r))
        else:
            if path.startswith("/json/list"):
                body = json.dumps([{"id": "mock", "type": "page", "url": "http://mock/",
                                    "webSocketDebuggerUrl": PAGE}])
                c.sendall(("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n"
                           "Connection: close\r\n\r\n%s" % (len(body), body)).encode())
            else:
                c.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
    except Exception as e:
        open("/tmp/mock_cdp_ws.txt","a").write("err %r\n" % (e,))
    finally:
        c.close()

srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("0.0.0.0", PORT)); srv.listen(8)
while True:
    c, _ = srv.accept()
    threading.Thread(target=handle, args=(c,), daemon=True).start()
