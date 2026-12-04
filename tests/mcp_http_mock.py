#!/usr/bin/env python3
"""最小 MCP Streamable HTTP 服务端，用于验证 AgentOS 的远程 MCP 客户端。

只实现 initialize / notifications/initialized / tools/list / tools/call；
响应使用 SSE（text/event-stream），并下发 Mcp-Session-Id，覆盖真实 MCPG 的会话路径。
"""
import argparse
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SESSION = "mock-session-1"
PROTOCOL = "2025-06-18"


class Handler(BaseHTTPRequestHandler):
    token = "test-key"
    require_auth = True
    calls = 0
    accept_version = None

    def log_message(self, fmt, *args):
        pass

    def _auth(self):
        if not self.require_auth:
            return self.headers.get("Authorization", "") == ""
        return self.headers.get("Authorization", "") == "Bearer " + self.token

    def _send_json(self, code, obj):
        raw = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Mcp-Session-Id", SESSION)
        self.end_headers()
        self.wfile.write(raw)

    def _send_sse(self, obj):
        raw = ("event: message\n" + "data: " + json.dumps(obj, separators=(",", ":")) + "\n\n").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Mcp-Session-Id", SESSION)
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def do_POST(self):
        if self.path != "/mcp":
            self._send_json(404, {"error": "not found"})
            return
        if not self._auth():
            self._send_json(401, {"error": "bad bearer"})
            return
        n = int(self.headers.get("Content-Length", "0"))
        try:
            req = json.loads(self.rfile.read(n) or b"{}")
        except Exception:
            self._send_json(400, {"error": "bad json"})
            return
        method = req.get("method", "")
        if method == "notifications/initialized":
            self.send_response(202)
            self.send_header("Mcp-Session-Id", SESSION)
            self.end_headers()
            return
        rid = req.get("id")
        if method == "initialize":
            pv = (req.get("params") or {}).get("protocolVersion")
            if Handler.accept_version and pv != Handler.accept_version:
                self._send_json(400, {"jsonrpc": "2.0", "id": rid, "error": {
                    "code": -32602, "message": "unsupported protocolVersion %s" % pv}})
                return
            self._send_sse({"jsonrpc": "2.0", "id": rid, "result": {
                "protocolVersion": pv or PROTOCOL,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "mcp-http-mock", "version": "1.0"},
            }})
        elif method == "tools/list":
            self._send_sse({"jsonrpc": "2.0", "id": rid, "result": {
                "tools": [
                    {"name": "echo", "description": "回显", "inputSchema": {"type": "object"}},
                    {"name": "search", "description": "搜索", "inputSchema": {"type": "object"}},
                ]
            }})
        elif method == "tools/call":
            params = req.get("params") or {}
            Handler.calls += 1
            self._send_sse({"jsonrpc": "2.0", "id": rid, "result": {
                "content": [{"type": "text", "text": "mcp-http-echo-ok"}],
                "isError": False,
                "tool": params.get("name"),
                "calls": Handler.calls,
            }})
        else:
            self._send_json(200, {"jsonrpc": "2.0", "id": rid, "error": {"code": -32601, "message": "method not found"}})


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=18080)
    ap.add_argument("--token", default="test-key")
    ap.add_argument("--accept-version", default=None,
                    help="只接受这个 MCP 协议版本，用于测 2024-11-05 降级")
    ap.add_argument("--no-auth", action="store_true",
                    help="匿名模式：只接受不带 Authorization 的请求")
    a = ap.parse_args()
    Handler.token = a.token
    Handler.require_auth = not a.no_auth
    Handler.accept_version = a.accept_version
    srv = ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    print(f"mcp-http-mock on 127.0.0.1:{a.port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
