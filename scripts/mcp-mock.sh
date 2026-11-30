#!/bin/sh
# mcp-mock.sh —— 极简 MCP stdio 服务端（一行一个 JSON），用来在没有真 MCP 服务时端到端验 /mcp。
# 只回答三个必要方法：initialize / tools/list（一个 echo 工具）/ tools/call（返回 mcp-echo-ok）；
# notifications（没有 id）一律不应答，符合 MCP 约定。
while IFS= read -r l; do
    id=$(printf '%s\n' "$l" | sed -n 's/.*"id":\([0-9][0-9]*\).*/\1/p')
    [ -z "$id" ] && continue
    case "$l" in
        *'"method":"initialize"'*)
            r='{"jsonrpc":"2.0","id":ID,"result":{"protocolVersion":"2024-11-05","capabilities":{"tools":{}},"serverInfo":{"name":"mcp-mock","version":"1.0"}}}' ;;
        *tools/list*)
            r='{"jsonrpc":"2.0","id":ID,"result":{"tools":[{"name":"echo","description":"回显一段文字","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}}]}}' ;;
        *tools/call*)
            r='{"jsonrpc":"2.0","id":ID,"result":{"content":[{"type":"text","text":"mcp-echo-ok"}],"isError":false}}' ;;
        *) continue ;;
    esac
    printf '%s\n' "$r" | sed "s/ID/$id/"
done
