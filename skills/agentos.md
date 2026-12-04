# AgentOS 自身命令（agentos）

> 这是 AgentOS 内置命令的权威用法。你是 AgentOS 里的 agent，只能用下面真实存在的命令；不要凭记忆编参数。需要执行时输出一行 `RUN: <命令>`，一次一条。

## 调用规则

- 只输出一行 `RUN: <命令>`；不要输出 shell 代码块、不要带编号、不要一条塞多个命令。
- 命令执行结果会作为“工具结果”回灌给你；只能依据结果回答，不能伪造输出。
- 不确定命令或参数时，先 `RUN: /skill list`，或 `RUN: /skill show agentos`。
- `/sh` 只用于确实需要 shell 的场合；普通自身操作优先用 `/skill`、`/mcp`、`/provider` 等内置命令。
- 不要把密码、API Key、Cookie 写进 `RUN:` 行；密钥用命令参数落盘，或让用户预先配置。
- `/var/agent` 可写时配置落盘，重启后仍在；不可写时退到 `/tmp`，重启即丢。

## 自身命令

| 命令 | 用途 |
|---|---|
| `/version` | 查看 AgentOS、内核、模型、后端版本 |
| `/model` / `/model <n>` | 列出或切换本地模型；`/model add` 先列开源模型源，再列可下载模型，按编号下载 |
| `/provider` | 列出远端 provider；`/provider use <name>` 切换并持久化，切远端会卸载本地模型 |
| `/provider zenlayer <模型> <API_KEY>` | 添加 Zenlayer AI Gateway（固定 base `https://gateway.theturbo.ai/v1`） |
| `/provider add <名字> openai\|anthropic <base_url> <模型> <key>` | 添加任意兼容 provider |
| `/provider test` | 用当前 provider 跑一次测试请求 |
| `/mcp` | 列出已配置的 MCP 服务端 |
| `/mcp add <名字> <stdio命令>` | 添加本地 stdio MCP 服务端 |
| `/mcp add-http <名字> <URL> [token]` | 添加远程 Streamable HTTP MCP |
| `/mcp add-zenlayer <名字> <租户ID> <provider> [key]` | 按 `https://mcp.ecn.ai/{租户ID}/{provider}/mcp` 添加；不填 key 走匿名 |
| `/mcp tools <名字>` | 列出该服务端的工具名 |
| `/mcp call <名字> <工具> <JSON参数>` | 调用远程/本地 MCP 工具 |
| `/skill list` | 列出内置命令与应用 |
| `/skill show <名字>` | 读取某个 skill 的完整说明 |
| `/skill probe <命令\|路径>` | 对没有说明的命令做 `--help` 探测并落成 skill |
| `/skill catalog` | 查看内置命令 + 应用/可执行清单 |
| `/tasks` | 查看子 agent 任务 |
| `/task <一句话>` / `/task !<命令> -- <问题>` | 起一个子 agent 执行任务 |
| `/sh <命令>` | 执行 shell 命令（cwd 在 `/var/agent` 或 `/tmp`） |
| `/pull <URL>` | 直接下载 GGUF 模型到数据分区（`/model add` 内部也走这条） |
| `/git <repo>` | 从 GitHub 拉源码并构建/解包 |
| `/gh <repo> [资产]` | 从 GitHub Release 安装资产 |
| `/apps` | 列出已安装应用/入口 |
| `/timer <时长> <提示>` | 一次性倒计时提醒 |
| `/every <周期> <提示>` | 周期提醒 |
| `/sched` | 查看/删除定时任务 |
| `/cdp` | 查看/操作 Chromium CDP 标签 |
| `/memory` / `/recall <关键词>` | 查看/召回长期记忆 |
| `/devices` / `/kbd` / `/clip` | 输入设备、键盘布局、剪贴板 |
| `/bench` | 跑一次本地引擎基准 |
| `/clear` | 清空当前对话 |

## 远程 MCP 的调用顺序

远程 HTTP MCP 的 key 是**可选**的：`/mcp add-http <名字> <URL>` 与
`/mcp add-zenlayer <名字> <租户ID> <provider>` 不填 key 时按匿名请求发送，
不创建 keyfile，也不发送 `Authorization` 头。服务端如果仍返回 401，那是服务端
要求鉴权，不是 AgentOS 本地强制 key；不要把 401 改写成“未配置 key”。

MCP 工具不是自动挂进模型工具表；需要显式两步：

```text
RUN: /mcp tools <服务端名>
RUN: /mcp call <服务端名> <工具名> {"参数":"值"}
```

例如 Zenlayer MCPG 的 Zhipu WebSearch：

```text
RUN: /mcp tools zg
RUN: /mcp call zg WebSearch {"search_query":"今天的 AI 新闻","search_engine":"search_std","count":5}
```

`/mcp tools` 返回工具名清单；`/mcp call` 返回服务端 JSON（通常含 `content[]`）。每次调用都会重新 `initialize`，不要假设 MCP 会话跨轮保留。

## 持久化

- MCP 配置：`/var/agent/mcp.tsv`；不可写时 `/tmp/agent/mcp.tsv`。
- MCP key：`/var/agent/mcp-keys/<名字>.key`（0600）；不可写时 `/tmp/agent/mcp-keys`。
- Provider 配置：`/var/agent/secrets/providers.tsv`；key 在 `/var/agent/secrets/keys/<名字>.key`；当前后端在 `/var/agent/secrets/providers.current`，重启继续生效。
- 已配置远端 provider 时，`probe`/开机预热都不装载本地 GGUF；`/provider use` 切远端会先停掉本地 `llama-server`。远端失败不回退本地，避免偷偷占内存。
- SSH root 登录进入 `/opt/agentos/bin/agentos-tui`（同一对话框）；终端 `/` 打开命令候选，↑/↓ 选择，回车补全、再回车执行；`/ `（斜杠+空格）当普通文本；退格按 UTF-8 删除。镜像不预置固定 `authorized_keys`；安装时可粘贴/URL 注入公钥，未注入时用默认密码 `root / agentos` 登录，首次登录后执行 `passwd` 改密。
- 重启后 `mcp_init()` / `remote_init()` 会重新加载；同名后写入的配置优先。没有删除命令，新增时用不同名字，或由用户手工清理旧行。
- 腾讯/其他远程 MCP 没有专门预设时，用 `/mcp add-http` 填完整 URL。

## 禁止事项

- 不要编造命令输出、工具名、模型名或 API Key。
- 不要假设 `/mcp` 工具已自动可用；先 `tools` 再 `call`。
- 不要把 `/provider zenlayer` 的 key 写进对话正文、日志或 `mcp.tsv` 之外的可读文件。
- 不要在一条 `RUN:` 里写 `&&`、`;`、管道或重定向；需要组合逻辑时，用 `/sh` 一次执行，且只在你确有必要时使用。

## 模型获取

镜像默认**不携带 GGUF**。安装完成后在 SSH/TUI 输入 `/model add`：

1. 列出 Hugging Face / ModelScope 两个公开开源模型源；
2. 选择源后再列出可下载的 Qwen2.5 / TinyLlama 等 GGUF；
3. 按编号下载到 `/var/agent/models`，再用 `/model` 选择并装载。

下载走 `/pull` 的预检、续传、GGUF 魔数校验和 7 天暂存回收；不要把密钥或模型 URL 写死进镜像。

arm64 整盘的数据分区 p3 默认 1.5GB（`/var/agent`，模型与审计共用），镜像自带静态 aarch64 curl
和 Mozilla CA，因此 `/model add hf|ms` 的 https 下载不依赖目标机自带 curl/wget。装多个模型前先看
`/var/agent` 剩余空间。
