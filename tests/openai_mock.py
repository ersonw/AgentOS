#!/usr/bin/env python3
"""最小 OpenAI 兼容 SSE 服务端，用于验证 AgentOS 的 AIG provider 路径。"""
import argparse
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Handler(BaseHTTPRequestHandler):
    token = "test-key"

    def log_message(self, fmt, *args):
        pass

    def do_POST(self):
        if self.path != "/v1/chat/completions":
            self.send_error(404)
            return
        if self.headers.get("Authorization", "") != "Bearer " + self.token:
            self.send_response(401)
            self.end_headers()
            return
        n = int(self.headers.get("Content-Length", "0"))
        try:
            req = json.loads(self.rfile.read(n) or b"{}")
        except Exception:
            self.send_error(400)
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        for part in ("AIG", "-", "ok"):
            chunk = {"id": "mock", "object": "chat.completion.chunk",
                     "choices": [{"index": 0, "delta": {"content": part}, "finish_reason": None}]}
            self.wfile.write(("data: " + json.dumps(chunk, separators=(",", ":")) + "\n\n").encode())
            self.wfile.flush()
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=19092)
    ap.add_argument("--token", default="test-key")
    a = ap.parse_args()
    Handler.token = a.token
    srv = ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    print(f"openai-mock on 127.0.0.1:{a.port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
