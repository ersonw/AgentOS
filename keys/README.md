# AgentOS SSH 公钥

这里只放**公钥** `agentos_ed25519.pub`，用于镜像构建时写入
`/root/.ssh/authorized_keys`（客户端仍需持有对应私钥才能登录）。

私钥 `agentos_ed25519` 与 dropbear 主机私钥
`dropbear_ed25519_host_key` **不属于仓库、Release 或任何公开资产**：
一旦公开，任何拿到仓库的人都能以 root 登录所有使用该公钥的 AgentOS
镜像。CI 如果需要私钥，只能写入 GitHub Actions Secret（加密、不进仓库），
或改为每个环境单独生成密钥对。
