# AgentOS 构建与移植说明

这份文档区分两条路径：

1. **源码编译检查**：只需要一台带 C 工具链的 Linux，验证 PID1、用户态和 ABI 测试能编出来。
2. **完整镜像构建**：在源码之外还需要推理引擎、静态 SSH 工具、arm64 sysroot 等第三方产物；
   脚本不会伪造这些输入，缺什么就报什么。

## 1. 干净 checkout 的最小编译

已验证的依赖只有 `build-essential`（Ubuntu 22.04）：

```bash
sudo apt-get install -y build-essential file
bash scripts/build-check.sh
```

脚本等价于：

```bash
make init          # build/agent-init-static + build/agentos-tui-static
make abi           # 50 例越权拦截 + 审计哈希链重放
make test          # 非 PID1 冒烟
```

arm64 交叉编译（需要 `gcc-aarch64-linux-gnu`）：

```bash
sudo apt-get install -y gcc-aarch64-linux-gnu libc6-dev-arm64-cross
make BUILD=build-arm64 CC=aarch64-linux-gnu-gcc init
file build-arm64/agent-init-static   # 应为 ARM aarch64, statically linked
```

`scripts/build-check.sh` 会自动检测交叉编译器；没有则跳过 arm64，不把跳过伪装成通过。
GitHub Actions 的 `Build check (source)` 工作流跑同一条命令，不构建镜像、不发布资产。

## 2. 完整镜像的输入

主线脚本默认读取 `AGO_ROOT`（默认 `/home/user/agentos`）。在另一台机器上可以显式指定：

```bash
export AGO_ROOT="$HOME/agentos"
mkdir -p "$AGO_ROOT"
bash scripts/ci-inputs.sh          # 把 vendor/kernel 摆成脚本需要的布局
```

`vendor/kernel/` 已包含 x86 内核、51 个引导期模块和静态 busybox；`vendor/kernel-arm64/`
同理。它们足以复现 initrd，但**不包含**下面这些需要构建者提供的输入：

| 输入 | 主线脚本读取位置（默认） | 说明 |
|---|---|---|
| llama.cpp 引擎 | `$AGO_ROOT/llama.cpp/build-base/bin` | 按 `LLAMA_TAG` 构建；release.yml 用 `b12845` |
| AVX2/AVX-512/SVE 变体 | `$AGO_ROOT/llama.cpp/build-{avx2,avx512,arm64-sve}/bin` | 可选；缺变体只影响对应 CPU 后端 |
| 静态 dropbear 客户端/服务端 | `$AGO_ROOT/dropbear/build-x86` 或 `build-arm64-srv` | 仓库不含第三方 SSH 二进制；需自行构建 |
| SSH 主机密钥 | `$AGO_ROOT/keys/dropbear_ed25519_host_key` | 构建期生成；私钥禁止入库或上传 Release |
| SFTP 子系统 | `/usr/lib/openssh/sftp-server` | `apt install openssh-sftp-server` |
| x86 e2fsprogs | `/usr/sbin/mke2fs`、`/usr/sbin/resize2fs` | `apt install e2fsprogs` |
| arm64 sysroot | `$AGO_ROOT/arm64-base` | arm64 浏览器依赖闭包；需真实 arm64 rootfs |
| CustomBrowser `.run` | `build/custombrowser-in/CustomBrowser-linux-<arch>.run` | 可选；没有时 `11b` 明确跳过浏览器本体 |

指定自定义位置时用对应环境变量，不要改脚本里的默认值：

```bash
SRC_ENGINE=/path/to/llama.cpp/build-base/bin \
SSH_BIN_DIR=/path/to/dropbear/build-x86 \
SSH_KEYDIR=/path/to/keys \
bash scripts/06-payload.sh
```

`CB_RUN=/path/to/CustomBrowser-linux-x64.run bash scripts/11b-custombrowser-full.sh`
可以把浏览器本体装进 payload；没有该文件时镜像仍可构建，但不会带浏览器本体，
`cbmcpd` 仍会按架构从 `vendor/cbmcpd/` 装入。

## 3. 已实测的干净克隆基线

2026-12-04 在 `/tmp` 重新 clone 本仓库后实测：

- `make init`：rc=0，产出 `build/agent-init-static`（1.7 MB）与 `build/agentos-tui-static`（889 KB）；
- `make abi`：rc=0，越权 50/50 拦截、审计 4 条哈希链重放一致；
- `make test`：rc=0，非 PID1 冒烟进入字体/IME/离屏渲染路径；
- `make BUILD=build-arm64 CC=aarch64-linux-gnu-gcc init`：rc=0，arm64 静态 ELF。

这些是“源码能不能编译”的证据，不等于完整镜像已在新环境验证。完整镜像仍需上表的
第三方输入，并按 `README.md` 的装机步骤逐段执行。

## 4. 可移植性边界

- 源码、Makefile、字体/拼音表、`vendor/` 内核与静态 curl/cbmcpd 已入库；克隆后不需要
  再生成字体。
- 旧实验脚本（`01-rootfs.sh`、`02-payload.sh`、`05b-tiny-initramfs.sh` 等）仍保留原开发机
  路径写法，不属于本文档描述的主构建链；新环境请用 `05c → 06 → 09 → 08 → 07`。
- GitHub Release 自动构建工作流依赖私有/大体积输入（CustomBrowser、dropbear 等），
  当前停用；恢复前必须确认 runner 上有这些输入，且不会覆盖已人工验证的 Release 资产。
