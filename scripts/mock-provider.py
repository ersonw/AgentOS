#!/usr/bin/env python3
"""mock-provider.py —— 假"远端模型平台"，用来在没有真 key 的环境里端到端验 /provider。

用法：python3 scripts/mock-provider.py [端口，默认 8099]
  OpenAI 兼容：POST {任意}/chat/completions → SSE "data: {\"choices\":[{\"delta\":{\"content\":\"…\"}}]}" + [DONE]
  Anthropic  ：POST {任意}/messages        → SSE content_block_delta/"text" + message_stop
guest 侧（QEMU slirp 里宿主机就是 10.0.2.2）：
  /provider add mock openai    http://10.0.2.2:8099/v1 mock-model
  /provider add anth anthropic http://10.0.2.2:8099/v1/anth claude-mock
  /provider use mock           然后随便发一句话
收到的请求体会写到 /tmp/mock-provider-req.json（含 path / 鉴权头 / body），用来核对"我们到底发了什么"。
"""
import json, sys, time
from http.server import BaseHTTPRequestHandler, HTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8099

class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def do_POST(self):
        n = int(self.headers.get("content-length", 0))
        body = self.rfile.read(n).decode("utf-8", "replace")
        with open("/tmp/mock-provider-req.json", "w") as f:
            json.dump({"path": self.path,
                       "authorization": self.headers.get("authorization"),
                       "x-api-key": self.headers.get("x-api-key"),
                       "anthropic-version": self.headers.get("anthropic-version"),
                       "body": body}, f, ensure_ascii=False)
        self.send_response(200)
        self.send_header("content-type", "text/event-stream")
        self.send_header("connection", "close")
        self.end_headers()
        if "messages" in self.path:
            self._anthropic()
        else:
            self._openai()

    def _openai(self):
        for piece in ["mock ", "endpoint ", "reply ", "ok"]:
            d = {"choices": [{"delta": {"content": piece}, "index": 0}]}
            self.wfile.write(("data: " + json.dumps(d, ensure_ascii=False) + "\n\n").encode())
            time.sleep(0.05)
        self.wfile.write(b"data: [DONE]\n\n")

    def _anthropic(self):
        self.wfile.write(b'event: message_start\ndata: {"type":"message_start","message":{"id":"msg_1"}}\n\n')
        for piece in ["anthropic ", "stream ", "works"]:
            d = {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": piece}}
            self.wfile.write(("event: content_block_delta\ndata: " + json.dumps(d, ensure_ascii=False) + "\n\n").encode())
            time.sleep(0.05)
        self.wfile.write(b'event: message_stop\ndata: {"type":"message_stop"}\n\n')

    def log_message(self, *a):
        pass

print(f"mock provider on 0.0.0.0:{PORT}", flush=True)
HTTPServer(("0.0.0.0", PORT), H).serve_forever()
