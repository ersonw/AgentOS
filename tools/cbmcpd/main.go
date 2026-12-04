// cbmcpd — CustomBrowser MCP Streamable HTTP 前端
//
// 为什么要这个进程：AgentOS 的 /mcp 客户端只会发 HTTP POST，而
// custombrowser -mcp 是“一行一个 JSON”的 stdio 服务。cbmcpd 把两者接起来，
// 监听 127.0.0.1:9333/mcp，POST 原样转给子进程，读一行原样返回。
//
// 设计取舍：
//   - 子进程懒启动：开机时浏览器后端可能还没起来，先监听、不拉 CEF；
//   - 每个请求串行转发：custombrowser -mcp 本身无并发会话状态，串行最稳；
//   - 失败就杀子进程，下一次请求重拉，避免坏管道把后续请求一起拖死。
package main

import (
	"bufio"
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"os/exec"
	"strings"
	"sync"
	"time"
)

const (
	sessionID      = "cb-local"
	protocolVer    = "2024-11-05"
	defaultBin     = "/opt/agentos/custombrowser/bin/custombrowser"
	defaultSocket  = "/var/agent/cbhome/.local/share/CustomBrowser/custombrowser.sock"
	maxRequestBody = 32 << 20
)

type mcpProxy struct {
	mu   sync.Mutex
	cmd  *exec.Cmd
	in   io.WriteCloser
	out  *bufio.Reader
	dead bool
}

func (p *mcpProxy) stopLocked() {
	if p.cmd == nil {
		return
	}
	if p.in != nil {
		_ = p.in.Close()
	}
	if p.cmd.Process != nil {
		_ = p.cmd.Process.Kill()
	}
	_, _ = p.cmd.Process.Wait()
	p.cmd = nil
	p.in = nil
	p.out = nil
	p.dead = false
}

func (p *mcpProxy) startLocked() error {
	bin := os.Getenv("CUSTOMBROWSER_BIN")
	if bin == "" {
		bin = defaultBin
	}
	if _, err := os.Stat(bin); err != nil {
		return fmt.Errorf("找不到 custombrowser: %s: %w", bin, err)
	}
	cmd := exec.Command(bin, "-mcp")
	cmd.Env = append(os.Environ(), "CUSTOMBROWSER_MCP_ENDPOINT="+endpoint())
	cmd.Stderr = os.Stderr
	in, err := cmd.StdinPipe()
	if err != nil {
		return err
	}
	out, err := cmd.StdoutPipe()
	if err != nil {
		_ = in.Close()
		return err
	}
	if err := cmd.Start(); err != nil {
		_ = in.Close()
		return err
	}
	p.cmd = cmd
	p.in = in
	p.out = bufio.NewReaderSize(out, 64*1024)
	log.Printf("cbmcpd: child pid=%d %s -mcp", cmd.Process.Pid, bin)
	return nil
}

func endpoint() string {
	if v := os.Getenv("CUSTOMBROWSER_MCP_ENDPOINT"); v != "" {
		return v
	}
	return defaultSocket
}

// forward 发一行 JSON 给子进程。needReply=false 用于 notifications/initialized：
// 这类请求没有 id，MCP 不会回包，不能等。
func (p *mcpProxy) forward(body []byte, needReply bool) ([]byte, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.cmd == nil || p.dead {
		p.stopLocked()
		if err := p.startLocked(); err != nil {
			return nil, err
		}
	}
	line := bytes.TrimRight(body, "\r\n")
	if _, err := p.in.Write(append(line, '\n')); err != nil {
		p.stopLocked()
		return nil, fmt.Errorf("写子进程失败: %w", err)
	}
	if !needReply {
		return nil, nil
	}
	resp, err := p.out.ReadBytes('\n')
	if err != nil {
		p.stopLocked()
		return nil, fmt.Errorf("读子进程失败: %w", err)
	}
	resp = bytes.TrimRight(resp, "\r\n")
	if len(resp) == 0 {
		return nil, fmt.Errorf("子进程返回空行")
	}
	if !json.Valid(resp) {
		p.stopLocked()
		return nil, fmt.Errorf("子进程返回非 JSON: %.160s", resp)
	}
	return resp, nil
}

func writeMCPHeaders(w http.ResponseWriter) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Mcp-Session-Id", sessionID)
	w.Header().Set("Mcp-Protocol-Version", protocolVer)
}

func (p *mcpProxy) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	if r.URL.Path != "/mcp" {
		http.NotFound(w, r)
		return
	}
	if r.Method != http.MethodPost {
		w.Header().Set("Allow", "POST")
		http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
		return
	}
	ct := r.Header.Get("Content-Type")
	if !strings.HasPrefix(strings.ToLower(ct), "application/json") {
		http.Error(w, "Content-Type must be application/json", http.StatusUnsupportedMediaType)
		return
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, maxRequestBody))
	if err != nil {
		http.Error(w, "read body failed", http.StatusBadRequest)
		return
	}
	if len(body) == 0 {
		http.Error(w, "empty body", http.StatusBadRequest)
		return
	}
	var req struct {
		JSONRPC string          `json:"jsonrpc"`
		ID      json.RawMessage `json:"id"`
		Method  string          `json:"method"`
	}
	if err := json.Unmarshal(body, &req); err != nil || req.Method == "" {
		http.Error(w, "invalid MCP request", http.StatusBadRequest)
		return
	}

	if strings.HasPrefix(req.Method, "notifications/") {
		if _, err := p.forward(body, false); err != nil {
			log.Printf("cbmcpd: notification 转发失败: %v", err)
			http.Error(w, "custombrowser unavailable", http.StatusBadGateway)
			return
		}
		writeMCPHeaders(w)
		w.WriteHeader(http.StatusAccepted)
		return
	}

	resp, err := p.forward(body, true)
	if err != nil {
		log.Printf("cbmcpd: 请求 %s 失败: %v", req.Method, err)
		http.Error(w, "custombrowser unavailable", http.StatusBadGateway)
		return
	}
	writeMCPHeaders(w)
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(resp)
}

func main() {
	addr := os.Getenv("CBMCPD_ADDR")
	if addr == "" {
		addr = "127.0.0.1:9333"
	}
	log.Printf("cbmcpd listening on %s", addr)
	p := &mcpProxy{}
	srv := &http.Server{
		Addr:              addr,
		Handler:           p,
		ReadHeaderTimeout: 15 * time.Second,
	}
	if err := srv.ListenAndServe(); err != nil && err != http.ErrServerClosed {
		log.Fatalf("cbmcpd: %v", err)
	}
}
