# AgentOS SSH 密钥边界

AgentOS 镜像**不再预置固定的客户端公钥**，所以这个目录不再保存
`agentos_ed25519.pub` 之类的授权公钥。

- 构建期只生成/携带 dropbear **主机密钥**，用于 SSH 服务端身份。
- 安装器在落盘前询问用户：粘贴一行公钥、从 URL 下载，或跳过。
- 公钥写到目标盘 p1 的 `/agentos-ssh/authorized_keys`，首次启动复制到
  `/root/.ssh/authorized_keys`（`/root/.ssh` 指向 `/var/agent/ssh`）。
- 重装时 p1 里的新公钥会覆盖旧 key；明确跳过注入时首启会删除旧 key，回到仅密码登录。
- 预制的 `raw/qcow2` 镜像不含 `/root/.ssh/authorized_keys`；没有注入公钥时
  仍可用默认密码登录：`root / agentos`。首次登录后请立即改密。

私钥 `agentos_ed25519` 与 `dropbear_ed25519_host_key` 只留在构建机本地，
不属于仓库、Release 或任何公开资产。
