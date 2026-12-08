# AgentOS

借用 Linux 内核当 HAL、把操作系统做在**用户态边界**上的 AI 原生系统：
开机直入对话框，没有 systemd 拉起的服务面、没有 shell、没有桌面，PID 1 就是 agent 主循环。

- 引擎：[llama.cpp](https://github.com/ggml-org/llama.cpp)（vendored，锁 `b80ec40`），全 GGUF 模型 + ggml 多后端
- 形态：Debian minbase 骨架 → squashfs → 磁盘镜像 / ISO，像装发行版一样装
- 显示：自绘 framebuffer 对话框（8×16 拉丁 + 16×16 CJK 点阵 + 自研拼音 IME），不用 X/Wayland
- 决策：定长动作 ABI（`EXEC 02 1024 256 ;`），模型只能选工具 + 传整数句柄，不能产出可执行代码
- 审计：FNV-1a 哈希链，逐条可重放

## 目录

```
src/       agent-init(PID1) / framebuffer / 位图字体 / 对话框 / 拼音 IME / 审计 / 动作 ABI
tools/     mkfont.py（TTF→AGF1 位图字体） mkpinyin.py（pinyin-data→输入法表）
tests/     ui_demo（无头渲染一帧） abi_test（越权拦截 + 哈希链重放）
scripts/   01-rootfs / 02-payload / 03-engine(后端矩阵) / 03-image / 04-run-qemu
           05b-tiny-initramfs（加电即跑）/ 06-payload（可搬运 payload）
font/      生成产物（不入库）
```

## 构建

干净 checkout 的源码编译（只依赖 `build-essential`）：

```bash
bash scripts/build-check.sh   # make init + make abi + make test + arm64 交叉编译（若装了交叉编译器）
```

分步等价命令：

```bash
make init        # PID1 + 静态 TUI
make abi         # 越权 50 例 + 审计重放（验收口径见 docs/PRODUCT_REQUIREMENTS_LEDGER.md）
make test        # 非 PID1 冒烟
make demo        # 可选：无头渲染一帧 → build/ui.png（需要 font/ 产物与 ImageMagick）
```

字体和拼音表已经随仓库提供，不再要求新环境先装 TTF 字体。完整镜像需要的引擎、
dropbear、arm64 sysroot、CustomBrowser `.run` 等第三方输入，以及 `AGO_ROOT` 的用法，
见 [`docs/BUILDING.md`](docs/BUILDING.md)。

## 装机

```bash
scripts/06-payload.sh  # build/payload = 安装后的 /opt/agentos（bin + lib/backends + share）
scripts/05b-tiny-initramfs.sh   # busybox + payload + 模型 → 503MB initramfs，加电即进对话框
scripts/03-engine.sh base|avx2|avx512|cuda|hip|vulkan   # 按 ISA / 显卡出后端变体
scripts/01-rootfs.sh   # debootstrap bookworm minbase + 发行版内核
scripts/03-image.sh    # ext4 镜像（M1）；M6 换五分区 GPT
scripts/04-run-qemu.sh # QEMU 启动 + 串口日志 + VGA 截图
```

宿主调试（无需重启、无需镜像）：

```bash
sudo ln -sfn "$PWD/build/payload" /opt/agentos
sudo ln -sfn /home/user/agentos/models /models
AGO_KEYS="nihao,SP,ENTER" ./build/agent-init-static   # 键序回放：输入法→引擎→对话框
AGO_FRAME=1 ./build/agent-init-static                 # 导出 /tmp/agentos-frame.ppm
```

## 硬件自适配

同一份 payload 装到任何 x86-64 机器上，靠**读真实节点**选后端，不写死配置：

| 机器实际情况 | 探测依据 | 用哪份后端 |
|---|---|---|
| 支持 avx512f | `__builtin_cpu_supports("avx512f")` | `lib/backends/avx512` |
| 支持 avx2 | 同上 | `lib/backends/avx2` |
| 老 CPU / TCG 虚拟机 | 以上都不成立 | `lib/backends/base`（SSE2 基线） |
| N 卡 + 闭源驱动 | `/dev/nvidia0` 存在 | `cuda` |
| A 卡 | `/sys/class/drm/card*/device/vendor == 0x1002` | `hip`，退 `vulkan` |
| 任意有 DRM 渲染节点 | `/dev/dri/renderD128` | `vulkan`（Mesa 三厂商通吃） |
| 没有显卡 | 以上皆无 | CPU 变体（不误判、不切换） |

保守原则：候选目录里**必须真有两个以上 `lib*.so`** 才 `setenv`，否则保持原路径——把能跑的环境改坏，比用不上 GPU 更糟。

输入走内核已提供的 evdev（USB 键盘即插即用，无需自写 USB 驱动）：
只认同时具备 `KEY_A / KEY_ENTER / KEY_SPACE` 的 `/dev/input/event*`，键码 → 拼音 → 候选 → 回车提交引擎。
无键盘机器用 `AGO_KEYS="nihao,SP,ENTER"` 回放同一条处理链（也可写进内核命令行，`/proc/cmdline` 会被解析）。

详见 `07-物理机兼容矩阵.md`（逐项状态与未验证边界）。

## 验收基线（实测，2026-11-29）

| 项 | 值 |
|---|---|
| 引擎生成吞吐 | 4 线程 54.6 tok/s（Xeon 8457C，AVX512） |
| 确定性 | 96 token 跨 1/4 线程逐字节一致 |
| 越权拦截 | 50/50 |
| 字体 | 拉丁 95 字 / CJK 7078 字（283 KB） |
| 输入法 | 418 音节 / 4632 字，`nihao`→`你好` |

## 明确不做

- 不自研内核驱动（N 卡裸机需 GSP 签名固件 + 闭源用户态，拿不到）
- 不自研推理算子（上游 ggml 后端已覆盖 cpu/cuda/hip/vulkan/musa/sycl/cann）
- 不做自己的模型协议（上游已支持 `-hf` / `-mu` / `-dr`(OCI)）

许可证：代码 MIT；字体随各自许可证（DejaVu / Arphic Public License）。


## 发布流程（GitHub Actions）

推一个 tag / 建一个 Release 会同时构建 x86_64 与 aarch64 两套 **ISO / img.gz / qcow2**：

| 产物 | 说明 |
|---|---|
| `AgentOS-<ver>-x86_64-install.iso` | x86 装机介质，BIOS + UEFI 双启动（直接 dd 到 U 盘） |
| `AgentOS-<ver>-arm64-install.iso` | arm64 UEFI 装机介质（El Torito EFI 启动，ISO 内带 p1/p2 资产） |
| `AgentOS-<ver>-x86_64.img.gz` | **直接可启动的 8G 整盘**（不是安装器）；`gzip -d` 后 dd 到磁盘即可开机 |
| `AgentOS-<ver>-arm64.img.gz` | **直接可启动的 arm64 GPT 整盘**（ESP + squashfs root）；`gzip -d` 后 dd 到磁盘 |
| `AgentOS-<ver>-x86_64.qcow2` | 同 x86 整盘的 qcow2（zstd 压缩簇），云主机直接挂 |
| `AgentOS-<ver>-arm64.qcow2` | 同 arm64 整盘的 qcow2（zstd 压缩簇） |

`img.gz` 是安装完成的磁盘镜像，不是安装器：直接 `gzip -dc ... | dd of=/dev/sdX bs=4M`。
安装器只走 ISO；不要再把 ISO 命名为 `img.gz`。默认不打包 GGUF，装完后用 `/model add` 下载。
arm64 整盘的数据分区 p3 默认 1.5GB（`/var/agent`，模型与审计共用）；镜像自带静态 aarch64 curl
与 Mozilla CA，`/model add hf|ms` 走 https 直链下载，不依赖目标机的 curl/wget。
arm64 的 ESP 额外带 `startup.nsh`：部分 UEFI 在空 NVRAM 下会先掉进 EFI Internal Shell，
脚本会自动执行 `\EFI\BOOT\BOOTAA64.EFI`，不需要人工敲 `fs0:`；正常固件仍直接走 BOOTAA64.EFI。

压缩选择是实测出来的：同一份 600MB 实体数据，`xz -9e` 用 4m26s 压到 523.5MB，
`zstd -19 --long=27` 用 1m35s 压到 524MB —— 差 1MB 却差 30 倍时间。数据本身是量化
GGUF + squashfs-gzip，已接近熵极限，再上更强的算法只是烧 CPU 不省流量。

仓库自带 `vendor/kernel/`（vmlinuz + 51 个 .ko + modules.dep + 静态 busybox，约 19MB），
所以 CI 不需要 Debian rootfs 也能复现同一套 initrd；`scripts/ci-inputs.sh` 负责把它摆成
`AGO_ROOT`（默认 `/home/user/agentos`）布局。主线构建脚本都接受该变量，换 home 目录时
`export AGO_ROOT="$HOME/agentos"` 即可，不必改脚本。引擎按 `LLAMA_TAG` 从 llama.cpp 源码构建
（`GGML_NATIVE=OFF`，可移植基线）。

`.github/workflows/build.yml` 只做干净 checkout 的源码编译检查，不依赖密钥、不构建镜像、
不发布资产；完整镜像仍按 `docs/BUILDING.md` 的输入清单执行。

镜像默认**不携带 GGUF**：`scripts/09-rootfs-squashfs.sh` 的 `BUNDLE_MODEL` 默认为 0，
`/models` 保持为空，ISO/p2 不再为默认模型多背 1.1 GB。安装完成后的首次启动会提示
`未安装模型`；在 SSH/TUI 输入 `/model add`，先列出 Hugging Face / ModelScope 两个公开
开源模型源，选定源后再列出可下载的 Qwen2.5 / TinyLlama GGUF，按编号下载到
`/var/agent/models`，然后 `/model` 选择并装载。需要把模型重新打进镜像时显式
`BUNDLE_MODEL=1 MODEL=/path/to.gguf` 重建 p2。

`GGML_NATIVE=OFF` 不等于"只有 SSE 基线"：b12845 起 cmake 会打多变体 dispatch
（`Adding CPU backend variant ggml-cpu: ...-mavx2`），运行期按 CPUID 自动选 AVX2，老 CPU 落 SSE，
所以同一份产物在 2008 年的机器和最新桌面机上都不会 SIGILL。

v1.0.0 发布资产实测（E302 起持续更新，下表为 E323 最新尺寸）：

本版在 E319 基础上修复内置 CustomBrowser/CEF 在 guest 里无法正常渲染、
`Page.captureScreenshot` SIGTRAP 或挂住、返回整页白屏的问题。原包装器强制的
`--headless=new --ozone-platform=headless`（OSR）在只读根 guest 里无法加载 Mesa
EGL/GLX vendor；退回 `X11SoftwareBitmapPresenter` 后 `XGetWindowAttributes` 失败，
截图就纯白或超时。E320 改为私有 Xvfb 窗口 X11 + `--use-gl=angle --use-angle=gl` +
Mesa `dri/swrast_dri.so`，过滤后端追加的 `--disable-gpu`/`--disable-gpu-compositing`
/headless 参数，并把 `XDG_CACHE_HOME`、fontconfig 和 DejaVu Sans 一起随镜像发布；
`LIBGL_ALWAYS_SOFTWARE=1`、`--use-angle=swiftshader`、`--headless=new` 均实测不可用，
不再作为回退路径。x86_64 与 aarch64 用真实安装盘在 QEMU 里跑 `cb serve` →
`cb create/start` → CDP `Page.captureScreenshot`，都返回 800×522 的可见 PNG，
页面标题与正文正常（证据见 `build/e320-evidence/`）。

Google 验收的 `/sorry/index` 是出口 IP 信誉拦截，不是 CEF 渲染缺陷：本轮 guest
直连出口为 `115.190.114.174`，到 Google 的连接直接超时；CBP 节点 `103.49.60.205`
会被 Google 判为自动化流量。AgentOS 不做验证码绕过，验收需换到未被拦截的出口
（本地宽带 `network_mode=off`，或换一个未被 Google 拦截的 CBP 节点）；同一镜像
访问本地页面和普通 HTTPS 站点不受影响。

本版在 E317 基础上修复远程 MCP「必须填 key 才能用」：`/mcp add-http` 与
`/mcp add-zenlayer` 的 key 改为可选，不填时按匿名请求发送，不创建 keyfile、
不发送 `Authorization`；有 key 时行为不变。真实服务端若仍返回 401，是服务端
要求鉴权，不是 AgentOS 本地强制 key。E319 用修复后的源码重建了双架构镜像，
并在 x86/arm64 QEMU guest 内用 `--no-auth` mock 实测 `initialize`、`tools/list`
与 `tools/call` 均通过。

本版在 E301 基础上修复 `/sh cb` 在 AgentOS 上报 `python3 is required`：原厂 `cb` 用
`python3 -c` 处理 JSON，且默认数据目录落到只读 `/root`、`serve` 依赖 BusyBox 没有的
`nohup`。E302 改成 `scripts/cb-agentos.sh`，JSON 由静态 `/opt/agentos/bin/jq` 处理，数据目录落
`/var/agent/cbhome/.local/share/CustomBrowser`，`serve` 用 `setsid`，并让后端使用
`/opt/agentos/bin/agent-cefclient` 包装器。x86/arm64 真实镜像均实测
`/sh cb`、`cb serve`、`cb create`、`cb start`、`cb status` 返回 rc=0，CDP `/json/list`
最终返回 `CEF_PAGE_OK_99`。同时保留 E301 的 PID1 reboot panic 修复、E300 的 TUI 长行
折行/PgUp/PgDn、CustomBrowser 内置和 E298 的 SFTP 修复、推理 SSE 增量与 `max_tokens=1024`。

| 资产 | 字节 |
|---|---|
| `AgentOS-v1.0.0-x86_64-install.iso` | 472,332,288 |
| `AgentOS-v1.0.0-x86_64-install.iso.zst` | 383,521,181 |
| `AgentOS-v1.0.0-x86_64.img.gz` | 406,040,728（解压 8.0 GiB） |
| `AgentOS-v1.0.0-x86_64.qcow2` | 401,801,216 |
| `AgentOS-v1.0.0-x86_64-root.squashfs` | 358,612,992 |
| `AgentOS-v1.0.0-aarch64-install.iso` | 518,033,408 |
| `AgentOS-v1.0.0-aarch64-install.iso.zst` | 356,600,566 |
| `AgentOS-v1.0.0-aarch64.img.gz` | 361,103,808（解压 1.88 GiB） |
| `AgentOS-v1.0.0-aarch64.qcow2` | 385,810,432 |
| `AgentOS-v1.0.0-aarch64-root.squashfs` | 339,738,624 |

从 Release 拉回 `*.img.gz` → `gzip -t` 校验 → `gzip -dc \| cp --sparse=always`（或直接 dd）→
QEMU 直接启动到 `interactive ready`，`/var/agent` 落盘、审计链写入正常。
x86 安装 ISO 默认进 GRUB 安装菜单；arm64 介质带 `startup.nsh` 兜底空 NVRAM 的 EFI Shell。

本地等价操作：
```bash
bash scripts/ci-inputs.sh
make init
bash scripts/06-payload.sh  # build/payload = 安装后的 /opt/agentos（bin + lib/backends + share）
bash scripts/05c-root-initrd.sh  # 必须在 06 之后：initrd 要装 TUI/dropbear/curl
bash scripts/09-rootfs-squashfs.sh && bash scripts/08-install-assets.sh
OUT=build/agentos-install2.iso DEFAULT=3 bash scripts/07-iso.sh  # 07 自动取 05c 刚生成的 zst/gz
# 纯 live 取证（没有安装资产）必须显式 ALLOW_LIVE_ONLY=1；07 默认拒绝缺 p1 的 ISO
# arm64 本地：12 先产 build/install-arm64/{p2.img,initramfs-root.cpio.zst}；07 会自动转 16
ARCH=aarch64 KERNEL=/home/user/agentos/arm64/k/boot/vmlinuz-6.1.0-50-arm64 \
  INITRD=build/install-arm64/initramfs-root.cpio.zst ASSETS=build/install-arm64 \
  OUT=build/agentos-arm64-install.iso DEFAULT=0 bash scripts/07-iso.sh
bash scripts/ci-install-image.sh      # -> build/release/{agentos-raw.img.gz, agentos.qcow2}
# arm64 直装盘：13 产出 build/install/agentos-arm64.img；发布打包见 release.yml 注释
OUT=build/install MODDIR=/usr/lib/grub/arm64-efi \
  K=/home/user/agentos/rootfs/boot/vmlinuz-6.1.0-50-arm64 \
  P2=build/install/p2.img INITRD=build/install/initramfs-root.cpio.zst \
  bash scripts/13-arm64-uefi-disk.sh
gzip -9 -c build/install/agentos-arm64.img > build/install/agentos-arm64.img.gz
qemu-img convert -U -O qcow2 -c -o compression_type=zstd \
  build/install/agentos-arm64.img /tmp/agentos-arm64.qcow2
```

## GPU 后端（CI 编不了，用脚本）

托管 runner 没有 GPU 也没有 nvcc/hipcc/glslc，所以 GPU 后端不进供应流程，改成在目标机上就地编：

```bash
bash scripts/10-gpu-backends.sh                 # 有谁编谁
CUDA_ARCH=75;86 bash scripts/10-gpu-backends.sh # 指定算力
AMDGPU_TARGETS=gfx1100 bash scripts/10-gpu-backends.sh
```

产物落 `build/payload/lib/backends/{cuda,hip,vulkan}/` 并自动补 `manifest.json`，随后重跑 09 → 08 → 07 把后端带进镜像。

运行时选择在 `src/hw.c:hw_pick_backend()`：链条是「专用后端 → Vulkan 兜底 → CPU 变体」，
判据是各目录里**自己的库文件名**（`libggml-cuda.so.1` / `libggml-hip.so.1` / `libggml-vulkan.so.1` / `libggml-cpu.so.1`）。

## 网络（默认 DHCP）

装好的系统不做任何配置就能联网：`src/net.c` 扫 `/sys/class/net/<if>/device` 找真绑定了驱动的网口
（不写死 eth0），拉链路 up，然后跑镜像自带的 `busybox udhcpc` 拿租约，再用 SIOCGIFADDR 读回地址。
日志里能看到 `net: eth0 up ip=10.0.2.15（DHCP）`，状态栏也会显示 `eth0 10.0.2.15`。

网卡驱动覆盖：`e1000 / e1000e / igb / ixgbe`（Intel）、`r8169 / 8139too`（Realtek 消费级主板）、
`virtio_net`（QEMU/KVM）、`ena`（AWS）、`hv_netvsc`（Hyper-V）、`usbnet`（USB 网卡）。

要静态地址就用 cmdline/env：`AGO_NET_IP=192.168.1.50/24 AGO_NET_GW=192.168.1.1 AGO_NET_DNS=223.5.5.5`，
不设就走 DHCP。想自证连通性可加 `AGO_NET_TEST=host:port`，会真的建一次 TCP 连接并把 rc 写进日志。

## Zenlayer AI Gateway / MCP Gateway（远端模型与远程 MCP）

AgentOS 的 `/provider` 与 `/mcp` 已支持接入 Zenlayer 两个产品。密钥只落本地 0600 文件，
不写进源码、不写进 `mcp.tsv`，也不出现在进程命令行。

### AI Gateway（AIG）

AIG 是 OpenAI 兼容数据面，统一地址 `https://gateway.theturbo.ai/v1`，鉴权 `Authorization: Bearer <API_KEY>`：

```text
/provider zenlayer <模型ID> <API_KEY>
/provider use zenlayer
/provider test
```

`<模型ID>` 用控制台 AI 网关里已启用的模型（例如控制台展示的 `gpt-*`、`claude-*` 或 Qwen 等），
AgentOS 不写死默认模型。`/provider use` 会把当前后端写入
`/var/agent/secrets/providers.current`，重启后继续生效；切到远端时会先停掉已装/正在装的
本地 `llama-server`，配置了远端后开机探测和预热都不再装载本地模型，避免白占 1.1 GB。
等价通用写法：

```text
/provider add zenlayer openai https://gateway.theturbo.ai/v1 <模型ID> <API_KEY>
```

密钥保存在 `/var/agent/secrets/keys/zenlayer.key`；`/provider` 只显示 key 是否存在。

### 推理过程、完整上下文与长期记忆

第三方 provider 的 `reasoning_content` / `reasoning` / Anthropic `thinking` 增量会解析并
显示为对话里的 `思考>` 缩进行；GUI 和 SSH TUI 共用同一份历史，SSH 空闲时也会自动重绘，
不需要再按一个键才看到思考或终答。推理文本只展示，不交给工具执行器，避免思考里的
`RUN:` 被误执行。

推理是**边收边显示**：远端子进程每收到一个 SSE reasoning 片段，就把当前累计文本写到
`/tmp/.ask.<pid>.out.live.think`；PID1 每轮读取并与上次内容比较，变化时从同一历史基线
重画，GUI 150 ms 内刷新、SSH TUI 看到历史版本号变化就重绘。这样首段思考在 HTTP 还没
结束时就出现，而不是等整轮收完才一次性渲染。临时重画只进内存，不写 `hist.log`，避免
每 100 ms 一次 `fsync`。正文答案仍在最终答复落盘后显示，不把带 `RUN:` 的中间文本提前
暴露到对话里。

每次提问发送完整历史，而不是只发当前一句话：

- `g_chat_ctx` 保留用户原话和最终回答，落盘 `/var/agent/chat_ctx.log`，重启后载入；
  落盘和 `memory.log` 写入都 `fsync`，强杀 QEMU/掉电后不会只留下一个空文件；
- 请求体上限 8 MiB 字符量（中文约 1M+ token，英文约 0.5–1M token 量级）；
  超过后不是静默丢弃，而是先把最早一段用户问题压成 `[上下文压缩]` 记忆，再按换行
  边界移除该段，下一轮请求仍能召回；
- `memory.log` 的长期记忆由 `mem_context()` 召回：整句命中优先，其次中文二字片段
  + 英文单词评分，取最高分 16 条；无命中时退最近 4 条；
- UI 可视历史只在超过 480 行时压到 400 行，压缩只影响显示窗口，完整对话仍由
  `chat_ctx.log` 保留。

记忆仍是本地关键词/片段评分，不是向量语义检索，也没有模型自动摘要；`/memory`
和 `/recall` 仍可查看/召回 `memory.log`。

### SSH TUI 历史与长行

SSH TUI 和 GUI 共用 `/var/agent/hist.log` 的对话历史。E299 起数据分区在 `ui_hist_load()`
之前挂载，重启后历史可恢复；E300 起不再对每条历史做 `%.110s` 字节截断，而是让终端按真实
列宽自动折行，并在底部提供 `PgUp/PgDn 历史` 按条翻页。实测一条 220 字节的 `AI>` 长行在
重启后完整显示到行尾 `TAIL`，不再只看到前半句。

E303 起 `/sh` 的输出不再硬截“前 10 行”：工具输出最多保留最后 120 行，历史超过 120 行时
在末尾显示总行数并提示用 `head/tail/grep` 缩小；工具输出超过 6000 字节时明确标注“已截断”。
实测 `seq 1 30` 在 x86 与 arm64 的真实 QEMU 镜像里都能看到 1～30；`seq 1 150` 在 x86
显示最后 120 行并给出“共 150 行”的提示。

E304 起再修单行硬截断：E303 仍用 `AI> %.240s` 把每行截到 240 字节，长 JSON、长路径或
单行日志会在行尾静默丢失。现在按 UTF-8 边界把超长行分成多条 `AI>`（每段最多 240 字节），
每条历史仍可 PgUp/PgDn 回看。x86 live ISO 与 arm64 新盘实测
`/sh seq 1 100 | tr '\n' ' '`：修复前历史只有 240 字节、停在 `83`；修复后拆成
`AI> 1 … 83` 240 字节 + `AI> 84 … 100` 52 字节，完整行尾为 `100`。`seq 1 150` 仍会
保留最后 120 行并显示“共 150 行”提示。

E305 起 SSH TUI 不再固定 13 条历史。`agentos-tui` 在登录和 `SIGWINCH` 时把 PTY 的
`rows;cols` 用 `ESC ] AGO;rows;cols BEL` 控制帧发给 PID1；`tui.c` 按真实行数布局、按真实
列宽折行，↑/↓ 单条滚动、PgUp/PgDn 按当前整屏翻页，长条目按屏高参与窗口计算。x86 与 arm64
实测 12/24/40 行终端：12 行屏输出 12 行、显示最后 6 条 AI；24 行屏输出 24 行、显示最后
18 条 AI；40 行屏显示全部 21 条 AI/31 行内容；再用 `/sh seq 1 50` 制造 50 条历史时，
40 行屏严格输出 40 行、显示最近 34 条（`AI> 17..50`）。24 行 PgUp 从 `AI> 3..20` 翻到
`AI> 1..13`，PgDn 回 `3..20`；40 行全放下时 PgUp 不再错误跳成只剩最老一条。40 列中文
100 字长行按 17+19+… 折行，屏幕仍保持 24 行。

E306 起 SSH TUI 支持终端鼠标滚轮翻历史。E305 只处理了键盘 ↑/↓、PgUp/PgDn；真实终端
把滚轮报成鼠标事件时，`agentos-tui` 没有打开鼠标上报，服务端也不认识 SGR 序列，滚轮要么
只触发终端原生 scrollback（TUI 全屏重绘后看不到历史），要么把 `64;10;10M` 原样写进输入行。
现在客户端登录后发 `ESC[?1000h ESC[?1006h`，退出/信号时发对应的 `l` 关闭；`tui.c` 解析
SGR `ESC[<64/65;x;yM` 与 X10 `ESC[M b x y`，非滚轮的点击/拖动一律吞掉。滚轮每格翻 3 条
历史，命令候选打开时移动候选，候选超过一屏时窗口跟随选中项（此前 ↓ 到第 9 条后选中项会
跑出可视区）。x86 live ISO 与 arm64 UEFI 盘实测：24 行、历史 35 条时基线 `AI> 13..30`，
3 格上滚到 `AI> 4..21`，3 格下滚回 `13..30`；单格上滚 `10..27`，X10 单格 `7..24`；
滚轮顶到最老页后为启动消息..`AI> 13`，下滚 20 格回 `13..30`。12 行屏基线 12 行/6 条
（`AI> 25..30`），上滚后 12 行/6 条（`22..27`）；40 行屏基线 40 行/33 条（`28..30`），
上滚后 40 行/33 条（`25..27`）。命令候选上滚选中 `/clear` 且窗口滚到底部；鼠标开关在
退出时成对恢复；`ssh host echo` 非交互路径仍返回 `NONINTERACTIVE_OK`。

E307 修复“一条历史比历史区高时顶穿窗口”。旧代码在单条历史超过历史区时回退到
“至少显示最新一条”，但仍把整条画出去：240 字节的 `AI>` 在 40 列、12 行终端折 7 行，
3 行头 + 7 行历史 + 3 行脚 = 13 行，输入行和提示行会被顶出 12 行窗口。现在按历史区
剩余行预算输出，超出时只显示末尾行并在顶部加 `… 前部已折叠，显示末尾`。x86 与 arm64
实测：12 行 240 字节单条由 13 行变为严格 12 行（折叠提示 + 末尾 5 行）；8 行严格 8 行
（提示 + 末尾 1 行）；8 行打开命令候选条时历史区让位，候选条优先，整屏仍严格 8 行；
24 行/40 行分别严格 24/40 行。12 行短历史仍严格 12 行/6 条
（`AI> 25..30`），24 行滚轮仍是 `13..30 → 4..21 → 13..30`，输入行保持 `你> `。

E322 修复命令候选的两个交互缺陷。其一，↑/↓ 选好命令后回车补出来的永远是**第一个匹配**
而不是选中项：回车分支先拿 `g_line+1` 和候选名做整串比较，不等就退回 `tui_first_match()`；
更根本的是渲染里的 `g_sel = pal_first` 把“默认高亮”和“用户真的选过”压成同一个变量。现在
新增 `g_sel_user` 记录用户是否动过选择（退格、追加字符、新连接都会清零），回车走
`tui_sel_valid() ? g_sel : tui_first_match()`，无匹配时原样保留输入并提示“无匹配”而不是乱填。
其二，Tab 以前落到可打印分支，`0x09` 被写进输入行、终端直接跳格，补全逻辑根本不存在。
现在 `tui_tab_complete()` 分三种情况：空行 Tab 打 `/` 打开候选；候选态下用户选过且与当前前缀
不同就补选中项，唯一匹配直接补全，多匹配先补到最长公共前缀、公共前缀已到底则挪一格选择给出
可见反馈；普通聊天文本或 `/ ` 命令参数里 Tab 一律吞掉不入行。x86_64 live ISO 与 aarch64 UEFI
盘都用真实 `ssh -tt` PTY 跑同一套 10 项按键断言全 PASS：`/`+↓↓+回车→`/sh`、`/m`+↓+回车→`/mcp`、
`/cle`+Tab→`/clear`、`/ta`+Tab→`/task` 再 Tab 挪选择再 Tab→`/tasks`、`hello`+Tab 保持 `hello`
且不含 `\t`、空行 Tab 打开候选；补测 `/m`+↓+Tab→`/mcp`、`/zzz`+回车保留原样、`/`+↓↓+回车
补出 `/sh ` 后接 `ls` 回车真实执行并回显目录（证据见 `build/e322-evidence/` 与
`build/e322-evidence-arm64/`）。arm64 全程 TCG 模拟、回屏比 x86 慢，断言脚本的固定等待会读到
上一帧，改成“连续 1.2 s 无新字节才算画完”后 10/10 通过，不是产品差异。

E323 装用户提供的新 CustomBrowser 双架构包并修 `/mcp tools` 截断。新包
（x64 sha256 `675ce061…c267b`、arm64 `21faa013…00fec`，2026-12-05 构建）与 E320
相比 `cefclient`/`libcef.so` 字节相同，变化在启动器与 `custombrowser-headless`
（web 控制台默认监听改成 `0.0.0.0:6081`）；两包经 `11b` 分别铺进 x86 与 arm64 的
payload，镜像从首启就直接带浏览器，不再需要数据盘补装。同时修 `src/mcp_http.c`
的 `tools/list` 缓冲：旧代码用 8 KB 栈缓冲装回包，cb 的 20 个工具实测 11,988 B，
第 15 个起被静默截断，`/mcp tools cb` 只显示 14 个，`browser_screenshot`、
`cdp_command` 都看不到；现在 `MAX_PAYLOAD=32768`，stdio 分支也一并对齐。x86_64 与
aarch64 live ISO 实测：`mcp.tsv` 首启默认 `cb<TAB>http<TAB>http://127.0.0.1:9333/mcp`，
`cbmcpd`/`cbserve` 开机自启、`cb health` 200；MCP `initialize` 200/335 B、
`tools/list` 200/11,988 B/20 个工具，`/mcp tools cb` 完整显示 20 个；`cb create` +
`CUSTOMBROWSER_CDP_PORT=9222 cb start` 后 CDP `/json/list` 标题正确，`/cdp shot`
返回 800×522 RGB PNG（x86 11,498 B、arm64 11,308 B），白底、标题与色块均可见；
MCP `browser_screenshot` 同样落盘 PNG。E322 的 Tab/回填四条断言在双架构复跑通过。
（首次用无背景色页面截图会得到 RGBA、RGB 全 0 的透明位图，验收页显式给
`body{background:#fff}` 即可，属 CEF 位图语义而非渲染失败。）

E324 把 CB 卸载回“不含浏览器本体”的状态，准备换新版本：删掉
`build/payload/custombrowser`（609M）与解包缓存 `build/custombrowser/{x64,arm64}`
（1,235M），E323 的两个 `.run` 归档到 `build/custombrowser-in/archive-e323/`，
`11b` 现在打印“没有 …CustomBrowser-linux-x64.run，跳过”（rc=0），
`09` 的 CB 装配段以 `[ -d "$PAYLOAD/custombrowser" ]` 为条件整段跳过；
CEF 系统库 `payload/lib/custombrowser`（222M）、`payload/browser/xkb`、
`cbmcpd`/`jq`/`agent-cefclient` 保留。新包到位后放回
`build/custombrowser-in/CustomBrowser-linux-{x64,arm64}.run` 再一次性全量重建。

E325 换装 CustomBrowser 1.0.0（GUI 包）。x64 包 323,444,042 B
（sha256 `07d69cb1…d4bbaf`）、arm64 包 328,993,808 B（`875e1442…684db8`），
落在 `build/custombrowser-in/new-20261206/`，用软链接回
`CustomBrowser-linux-{x64,arm64}.run`；tar.gz 偏移仍是 1002，`11b` 原样可用。
`11b` 按原厂 `install.sh --disable-gui` 的清单装：Go 后端、`cb`、
`custombrowser-headless`、`custombrowser-remote`、卸载器与完整 CEF；
GUI 包的 Qt6 宿主（`CustomBrowserQtHost`/`custombrowser-qt`/
`CustomBrowserDeveloper`）和 `payload/lib` 下的 Qt/ICU 不装——guest 缺
glvnd/xcb-cursor/xkbcommon-x11，Qt 宿主本来就起不来，embedded 工作区因此不可用，
AgentOS 继续走 Xvfb + 外部 cefclient。装完 `payload/custombrowser` 821M/901M
（CEF 156.0.8078.129，`libcef.so` 675M/703M），x86 ISO 519M、arm64 ISO 570M。
QEMU 双架构实测：`cb health` ok、首启 `/var/agent/mcp.tsv` 有默认 `cb`、
MCP `tools/list` 200/11,988 B/20 工具、`/cdp shot` 800×522 正常出图，MCP
`browser_navigate`/`browser_screenshot` 也可用。
注意新后端给 cefclient 加了 `--proxy-bypass-list=<-loopback>`，`network_mode=off`
的工作区打 `http://127.0.0.1` 会落到 Chrome 错误页（`file://` 正常，
`network_mode` 只接受 `cbp/proxy/off`），要访问本机 HTTP 服务需建 proxy/cbp 工作区。

E326 让 `cb web` 真正能远程打开。过去 `cb serve` 把 web 控制台绑在
`127.0.0.1:0`（随机回环端口），`cb web` 给出的 URL 也只能本机用。现在默认
监听 `0.0.0.0:${CUSTOMBROWSER_WEB_PORT:-6081}`，`web-console.json` 里带
`url`/`urls`/`token`/`listen`，`cb web` 直接打印可用地址；`cb view` 内部
访问 0.0.0.0 时改走 127.0.0.1。带 token 访问 200，不带 token 403。
只想本机用时设 `CUSTOMBROWSER_WEB_LISTEN=127.0.0.1:0` 回到回环临时端口。
注意变量必须先在本 shell 定好再传给 `custombrowser`，前置赋值不参与同一命令行
的后续展开，且注释不能夹在续行赋值中间。

另：根文件系统是只读 squashfs，`custombrowser-uninstall` 只能停进程、清数据目录，
删不掉 `/opt` 下的文件；换新包仍要重新构建镜像。

E327 换装 2026-12-07 的新包。x64 225,725,934 B（sha256 `d535af7a…`）、
arm64 224,155,718 B（`c7b1f4b0…`），CEF 156.0.8078.100，`libcef.so`
482,748,568/488,536,680 B，比 E325 包小约 100M。`11b` 仍按 `--disable-gui`
清单装，payload 539M/557M，x86 ISO 424M、arm64 ISO 468M。QEMU 双架构实测：
`cb health` ok、`listen=[::]:6081`、带 token 200/189,086 B、无 token 403、
MCP 21 工具/14,600 B；`file://` 页面经 MCP 截图 800×522 正常出图。

E328 换装官方 release-v1.0.0 包。x64 462,861,831 B（sha256 `cd5bdbb7…`）、
arm64 448,478,548 B（`47293274…`），后端与 CEF 版本都没变（156.0.8078.100），
但这版 `libcef.so` 带调试信息（`with debug_info, not stripped`），
1,945,630,504 / 2,114,372,896 B，payload 2.0G/2.2G（32 文件），比 E327 大一倍多；
x86 ISO 688,353,280 B、arm64 750,817,280 B。另：这版 tar 里混进 macOS 的
AppleDouble `._*` 元数据，`11b` 拷完 cef 后按名字清掉，Linux 镜像里不留。
QEMU 双架构实测同上：health ok、`[::]:6081`、带 token 200/189,086 B、
无 token 403、MCP 21 工具/14,600 B，`file://` 截图 800×522 正常。

E329 补齐 CEF 中文字库。镜像此前只把 `DejaVuSans.ttf` 铺进
`/opt/agentos/share/fonts`，`agent-cef-fonts.conf` 也只 prefer DejaVu Sans；
汉字没有字形，`cefclient` 打开中文页面全渲染成 □。现在
`11-browser-deps.sh` / `11c-arm64-browser-deps.sh` 在 DejaVu 之后再拷
`DroidSansFallbackFull.ttf`（4,033,420 B，28,601 字形），
`agent-cef-fonts.conf` 把 Droid Sans Fallback 加进 sans-serif / Sans /
system-ui 的 prefer 链并补 `lang=zh` 匹配；找不到 CJK 字体时构建直接失败。
Droid 只有 CJK 字形、没有拉丁，两份必须同时在 `/opt/agentos/share/fonts`，
只留一份另一类字会变方框。QEMU 双架构实测：`file://` 中文测试页
（“中文渲染测试 / 你好，世界 / 简体字、标点、数字 ABC 123”）CDP 截图
800×522，中英混排全部正常（修复前同一页中文全 □、截图 7,454 B，
修复后 24,491 B）；`cb web` 带 token 仍 200/189,086 B。
x86 ISO 690,450,432 B、arm64 752,914,432 B，p2 576,716,800 / 574,619,648 B。

E308 修复安装介质构建链。`05c-root-initrd.sh` 过去只接受 `1f8b0800` 作为 gzip 魔数，
但它自己用 `gzip -c` 生成的头是 `1f8b0808`（FNAME 标志），合法的 `.gz` initrd 会被
当场拒绝；同时 `05c` 有 zstd 时默认写 `.zst`，而 `release.yml` 与 README 又固定找
`build/install/initramfs-root.cpio.gz`，于是 CI/本地文档路径直接“缺 initramfs”。现在
gzip 魔数只校验前 3 字节 `1f8b08`，`07-iso.sh` 由调用方省略 `INITRD` 时自动选择
`05c` 刚生成的 `.zst` 或 `.gz`；README 的本地构建顺序也改为先 `06-payload` 再
`05c`（否则 initrd 里没有 TUI/dropbear/curl）。另外 gzip initrd 约 48MB，加上内核
8MB 与 x86 GRUB 模块 15MB 超过 64MB p1，`08-install-assets.sh` 会按实际文件自动把
p1 放大到 79MB，安装器的 p1/p2 几何仍从 p1.img 实测大小计算。QEMU 实测：gzip ISO
`agentos-e308-gzip-live.iso` 约 428M，能启动到 `interactive ready`；用它安装到
8G 盘，p1 LBA 2048/161792 扇区（79MB）、p2 LBA 163840/577536 扇区、p3 LBA
741376，`install: 完成，用时 9.9 s，共写 362 MB`，冷启动首启 `datapart` 格式化 p3、
SSH `NONINTERACTIVE_OK`；默认 zstd ISO 约 393M，同样启动到 `interactive ready`。

E309 修复 arm64 安装介质构建链。此前 `release.yml` 的 arm64 job 调 `08` 时，`08` 的
EFI 模块清单无条件带 `efi_uga`，而 arm64-efi 没有这个模块，`grub-mkimage` 直接
`cannot open .../efi_uga.mod`；即使绕过，`07-iso.sh` 仍按 x86 要求 `boot.img/core.img`，
arm64 又没有这两个资产。现在 `08` 按架构裁模块，并用 `du -smL` 跟随 GRUB 模块软链，
arm64 p1 从 64MB 自动放大到 69MB（kernel 32 + initrd 10 + GRUB 19 + 8 余量）；
arm64 的 p1 带 `startup.nsh`、串口改成 `ttyAMA0`；`07` 检测到 arm64 后先把新 p1 交给
`16-arm64-iso.sh`，用 `env` 传 `K/P2/ESP/OUT`，避免把赋值当成位置参数而回退到旧的
64MB ESP。`16` 的模块目录同时认 CI 的 `/usr/lib/grub/arm64-efi` 和本地解包目录，并把
release 传下来的越界 `DEFAULT=3` 夹到菜单范围。QEMU 实测：最终 arm64 安装 ISO
`agentos-e309-arm64-install.iso` 510,136,320 B，装到 8G 空盘 p1 LBA 2048/141312
（69MB）、p2 LBA 143360/638976（312MB）、p3 LBA 782336/15992833（8.2GB），
`install: 完成，用时 4.4 s，共写 8191 MB`；冷启动首启把 p3 格式化为 ext4
（8188.3MB，resize 8187.3→新分区末尾），SSH `NONINTERACTIVE_OK`，版本
`v1.0.0-7-g2420518`。arm64 live ISO 510,136,320 B，`LIVE_OK` 与同版本。x86 用同一份
`08` 重打 ISO 仍能到 `interactive ready`。arm64 的 p1 GRUB 仍会先打印 `com0` 串口
告警（内核 `ttyAMA0` 正常），属于后续串口终端清理边界。

E310 修发布介质链。README 承诺 x86_64/arm64 各有 `install.iso`、`img.gz`、`qcow2`
六件资产，但 `release.yml` 的 x86 job 只把 raw 压成 `raw.img.zst`，arm64 job 只上传
ISO 与 `root.squashfs`；用户拿到 Release 后发现没有文档里的 `img.gz`，而且 x86 的
`gzip -dc ... | dd` 命令对 `.zst` 不成立。进一步复现 arm64 直装盘路径时，
`13-arm64-uefi-disk.sh` 在 `cd espdir` 子 shell 里仍用相对 `$OUT/esp.img`，CI 的
`OUT=build/install` 直接让 `mcopy` 报 `Can't open ... No such file or directory`。
现在 `ci-install-image.sh` 直接产出 `agentos-raw.img.gz` 并做 `gzip -t`，release.yml
x86 改名为 `AgentOS-<ver>-x86_64.img.gz`；arm64 先由 `13` 生成真实 GPT 直装盘，再
gzip/qemu-img 成 `AgentOS-<ver>-aarch64.img.gz` 与 `.qcow2`。`13` 入口把 `OUT`
统一成绝对路径，ESP 大小按实际 kernel/initrd/EFI 自动放大（默认仍 64MB），p2
起始 LBA 随 ESP 实际大小计算。release.yml 的 arm64 qcow2 也先写 `/tmp` 再移入
发布目录，规避 FUSE 的 `Failed to get "resize" lock`。

E310 本地实测：x86 用 E309 回归 ISO 装 8G 盘（`install: 完成，用时 9.0 s，共写 347 MB`，
p1 2048/131072、p2 133120/577536、p3 710656/16064513），发布 qcow2 启动返回
`X86_QCOW_OK`，版本 `v1.0.0-6-gdff36b7`；`AgentOS-e310-x86_64.img.gz` 346,134,343 B，
raw 哈希 `3a33cdf9...4659` 与 `gzip -dc` 流哈希一致，sha256 `5797444b...c471`；
`.qcow2` 340,459,520 B / `238eb27a...f4c8`。arm64 用 `OUT=build/install` 的发布路径重建
直装盘（`2,008,023,040 B` / `cff844ca...354c`），打包 `.img.gz` 348,151,335 B /
`7f934a33...f7d4`、`.qcow2` 350,224,384 B / `3c394095...bb33`；qcow2 冷启动返回
`ARM_FINAL2_OK`、`v1.0.0-7-g2420518 2026-12-03T23:43:14Z aarch64`，`uname -m`
为 `aarch64`。`13` 修复前的相对 OUT 失败日志为 `build/e310-evidence/13-pre.log`。
这些数字是本地 QEMU/打包实测，不是 GitHub Actions 实跑。

E311 修 `07-iso.sh` 的静默降级。旧逻辑在 `ASSETS/p1.img` 不存在时只打印一行警告，
仍返回 rc=0 并生成一张带 "Install AgentOS" 菜单、却没有 `/boot/install/*.img` 的
ISO；QEMU 选安装项后 init 虽然挂上了 `/dev/sr0`，日志却是
`/dev/sr0(iso9660) 上没有安装资产`、`没找到带安装资产的介质`，安装器 rc=-1 后
把用户丢回 live。这样的“成功”安装盘如果漏跑 `08` 会被发布链直接上传。
现在 `07` 默认缺 p1 直接 rc=1（不产 ISO），只有显式 `ALLOW_LIVE_ONLY=1` 才生成
纯 live ISO，并且纯 live 菜单会去掉全部安装项、强制 `DEFAULT=0`；有资产时
`DEFAULT=3` 仍是安装项。E311 实测：修复前空资产构建
`build/e311-evidence/live-only-pre.iso` 51,437,568 B /
`a4c014b73589d2d0486fd587e92953307f9ba96165fee3bd3e1c8c21ac7c4905`，rc=0，
QEMU 日志 `live-only-pre-qemu.log` 在 17,787 ms 报安装失败、18,389 ms 仍
`interactive ready`；修复后空资产默认 rc=1、不产 ISO，显式
`ALLOW_LIVE_ONLY=1` 的 `live-only-allow.iso` 同样 51,437,568 B /
`d00ddb4a8cfb610815d5aefc2cd385d69ad964cd0aabb217bdc8f177697c7855`，
菜单只剩 6 项且 `set default=0`。用真实 `build/install` 资产重建
`build/e311-evidence/x86-install.iso` 414,420,992 B /
`df20e9d9ab887a1de94df28a275c85088645cdc937d132c9f7cf01fcd393d953`，装 8G 空盘：
`install: 完成，用时 4.8 s，共写 347 MB`，p1 2048/131072、p2 133120/577536、
p3 710656/16064513；冷启动 SSH `X86_E311_OK`、`v1.0.0-6-gdff36b7
2026-12-03T22:30:34Z x86_64`。`07` 只在本地/等价 CI 路径实测，未触发
GitHub Actions、未 push、未发版。

E312 修 arm64 安装盘 p1 的 GRUB serial 终端。`08-install-assets.sh` 的 p1 菜单原先
两架构共用 `serial --unit=0 --speed=115200`、`terminal_input console serial`、
`terminal_output console serial`；x86 的 com0/8250 可用，但 arm64 GRUB 的 serial
模块只实现 com0，没有 PL011，QEMU virt 与多数 arm64 服务器都没有 com0。结果每次
从 08 生成的 p1 启动都会先打印 `serial port \`com0' isn't found.` 和两条
`terminal \`serial' isn't found.`，然后才出菜单；无显示器的 arm64 机器在 GRUB
阶段没有串口菜单。修复后 `08` 按架构生成 `SERIAL_SETUP`：x86_64 保留三行串口
配置，aarch64 只写 `terminal_input console` / `terminal_output console`，内核仍用
`console=ttyAMA0,115200`；`13` 的直装盘 p1 本来就没有这三行，不受影响。E312 实测：
修复前 p1 69MB、`grub.cfg` 三行 serial，QEMU 日志 `arm64-p1-grub-serial-pre.log`
正好 3 条错误；修复后 p1 仍 69MB，`grub.cfg` 只剩 console 两行，直接启动到
`interactive ready` 1,591 ms、0 条 serial/terminal 错误。按正式 `07→08→16` 路径
重建 `AgentOS-e312-arm64-install.iso` 510,136,320 B / `3ec6cba9...7f3d`，装 8G 空盘
`install: [GPT] 完成，用时 7.1 s`，p1 LBA 2048/143359（69MB）、p2
143360/782335（312MB）、p3 782336/16775168；冷启动目标盘无串口错误，
`datapart` 把 p3 格式化为 ext4 并 resize，dropbear 监听 22，5,448 ms
`interactive ready`。x86 回归的 p1 仍 64MB 并保留三行串口配置。未 push、未发版。

E313 把 `cbmcpd` 固化进 AgentOS 的开机自启和 `/mcp` 默认列表。此前 `06`/`12`
的 payload 只放浏览器本体，`09` 没有 cbmcpd 装配分支，PID1 启动链也只起 sshd；
`mcp.c` 的 `mcp_init()` 在 `/var/agent/mcp.tsv` 不存在时直接返回空列表，所以镜像首启
既没有进程也没有默认服务端。现在：
- `tools/cbmcpd/main.go` 实现 HTTP `127.0.0.1:9333/mcp` 到
  `custombrowser -mcp`（一行一个 JSON）的桥，保持 `Mcp-Session-Id: cb-local` 和
  `Mcp-Protocol-Version: 2024-11-05`；`vendor/cbmcpd/` 带 x86_64 5,370,008 B、
  aarch64 5,177,496 B 两份静态二进制，`11b-custombrowser-full.sh` 在 `06` 与 `12`
  两条 payload 链都安装到 `bin/cbmcpd`，`09` 装配校验缺它直接失败。
- `init.c` 在 PID1 的 sshd 之后调用 `cbmcpd_spawn()`，日志落
  `/var/agent/cbmcpd.log`；`mcp.c` 首启只在 `mcp.tsv` 没有 `cb` 时追加
  `cb<TAB>http<TAB>http://127.0.0.1:9333/mcp<TAB>`，用户已有同名项（含旧 stdio 项）
  不覆盖。
- QEMU 实测：x86 装好盘冷启动 `cbmcpd pid=233`、1,892 ms；arm64 直装盘
  `pid=188`、1,349 ms；两架构 `POST /mcp initialize` 都是 200、335 B，
  `Mcp-Session-Id: cb-local`；x86/arm64 的 `/mcp tools cb` 均返回 cb 工具名。
  最终 `AgentOS-v1.0.0-x86_64.img.gz` 346,311,205 B、
  `AgentOS-v1.0.0-aarch64.img.gz` 350,821,282 B；ISO 分别为 415,457,280 B /
  513,837,056 B。

E314 修复安装器 `AGO_INSTALL_REBOOT=0` 路径的“装完不重启就丢 cbmcpd”缺陷。此前
`install_to_disk()` 成功返回后，只有默认的自动重启分支会离开安装器；显式不重启时
PID1 仍留在 initramfs，`/opt/agentos/bin/cbmcpd` 只存在于目标 p2，启动链必然报
`cbmcpd: 缺 /opt/agentos/bin/cbmcpd`。更深一层：即使切到目标根，内核 cmdline 里的
`AGO_INSTALL=auto` 会在目标 `/init` 的第二次 `env_from_cmdline()` 中重新出现，导致
再次进入安装器、把刚装好的盘当目标重跑。
- 成功且 `AGO_INSTALL_REBOOT=0` 时，现在先清 `AGO_INSTALL*`，再
  `switch_to_real_root()` 切到 `/dev/vda2`（arm64 为 `/dev/vdb2`），由目标 p2 的
  `/init` 继续启动，不再停在 initramfs。
- 目标根 `/init` 看到 `AGO_SWITCHED_ROOT` 时，会在第二次 cmdline 解析后再次清掉
  `AGO_INSTALL*`，避免二次安装。
- 安装失败回退 media live 时保留 `umount /install`：`media_live_root()` 需要重新
  mount 介质，已挂载会 `EBUSY`；E314 实测 300MB 小盘安装失败后成功从 `/dev/sr0`
  的 `p2.img` 挂 live 根。
- QEMU 回归：x86 安装成功 29.3 s，切目标根后 `cbmcpd pid=233` 1,820 ms，
  `mcp.tsv` 为 `cb<TAB>http<TAB>http://127.0.0.1:9333/mcp<TAB>`，没有二次安装；
  arm64 安装成功 20.2 s，切根后 `cbmcpd pid=185` 4,901 ms，同样没有二次安装；
  两架构 `POST /mcp initialize` 均 200、335 B。证据在
  `build/e314-evidence/x86-final-noreboot.log`、`arm64-fixed-noreboot.log`、
  `x86-fail-live-fallback.log`。未 push、未发版。

E315 补齐 `AGO_INSTALL_REBOOT=0` 的另一个分支：目标盘已经装过 AgentOS 时，
`install_to_disk()` 返回 `rc=2`，旧代码无条件 `reboot(RB_POWER_OFF)`，显式“不重启”
照样关机。现在先固定本轮 `reboot_wanted`，`rc=2` 且 `AGO_INSTALL_REBOOT=0` 时只记录
“跳过写盘”，卸载 `/install`、清 `AGO_INSTALL*`，再 `switch_to_real_root()` 切到已有
目标 p2；未设置或非 0 时保持原来的关机行为。切根前会清 `AGO_INSTALL_REBOOT`，所以
同时把重启判断前移，并让成功/已装/失败回退三个切根分支都 `goto install_path_done`，
避免“切根失败后又因为环境变量被清掉而误走默认重启”。
- x86 QEMU：已装 8G 盘 + `AGO_INSTALL=auto AGO_INSTALL_REBOOT=0`，13,166 ms 判
  `rc=2`，13,177 ms 切到 `/dev/vda2`，目标根 7 ms 忽略 cmdline 二次安装，
  `cbmcpd pid=234` 1,222 ms；SSH 读到 35 B 默认 `cb` 行，`POST /mcp initialize`
  200、335 B；90 s 内没有 `Power down`。同一 ISO 不带 `AGO_INSTALL_REBOOT=0` 的
  对照仍在 13,026 ms 判 `rc=2` 后 `Power down`。
- arm64 QEMU：已装 8G `vdb` + 同一组参数，2,647 ms 判 `rc=2`，2,754 ms 切到
  `/dev/vdb2`，目标根 9 ms 忽略二次安装，`cbmcpd pid=187` 1,198 ms；SSH 同样读到
  35 B 默认行，`POST /mcp initialize` 200、335 B。证据在
  `build/e315-evidence/x86-rc2-baseline.log`、`x86-rc2-fixed.log`、
  `x86-rc2-ssh.out`、`arm64-rc2-fixed.log`、`arm64-rc2-ssh.out`。未 push、未发版。

E316 把浏览器后端真正接进 AgentOS 的启动链。E315 之后 guest 里
`cbmcpd` 能在开机时监听 `/mcp`，但 `workspace_*` / `browser_*` 真正要连的
`custombrowser` 控制 socket 没有进程，调用会 `isError`。原厂
`custombrowser-headless` 又把数据目录写死在只读的 `/root/.local/share/CustomBrowser`，
且依赖 guest 里不存在的 `xvfb-run`（rc=127），所以不能直接照搬。
- `scripts/cb-agentos.sh`：只要 `/var/agent` 存在，就把 `HOME` 固定到
  `/var/agent/cbhome`，并导出 `CUSTOMBROWSER_DATA_DIR`；`cb serve` 不再经过
  `custombrowser-headless`，改为直接 `setsid custombrowser`，由脚本自己拉
  `/opt/agentos/bin/Xvfb`，不再要求 `xvfb-run`。
- `cb serve` 启动前先做 health 探测：旧 socket 存在但 health 不通时先删
  `custombrowser.sock`/`.rpc`，不再把上一轮遗留 socket 当成“backend started”；
  启动循环也改为“socket 存在且 health 通”才算成功。
- profile key 只有 43 B 时正常；若上一轮硬断电留下 0 B key，
  `custombrowser` 会报 `database key must decode to 32 bytes`。`cmd_serve`
  检测到 key 小于 43 B 时，把整个 profile 备份到
  `CustomBrowser.broken-<时间戳>`，重新 `-init`，并在初始化和后端 health
  通过后各 `sync` 一次，避免刚格式化的 ext4 在硬断电后只留下空 key。
- `src/init.c` 新增 `cb_serve_spawn()`：PID1 在 `sshd`、`cbmcpd` 之后启动
  `cb serve`，日志落 `/var/agent/cbserve.log`，`HOME`/数据目录固定到
  `/var/agent/cbhome`；缺 `cb`/`custombrowser`/`Xvfb` 时只记日志，不阻断启动；
  `AGO_NO_CB_SERVE=1` 可关闭。
- `scripts/09-rootfs-squashfs.sh` 把 `cb` 也加入 `/usr/bin`、`/bin` 软链；
  新盘 shell 里 `cb health` 不再依赖 python3。

x86 QEMU 实测（同一套新 ISO/新盘）：
- 最终 ISO 全新安装 `build/e316-evidence/x86-final-install.log`：30,630 ms
  `装机: 成功`，无重启切目标根；SSH `x86-final-install-ssh.out`：key 43 B、
  `cb health` 200、`cbserve.log` 只有 `backend started` 和 health 200。
  更早一版 `x86-install3.log` 的 30,751 ms 结果相同。
- 随后**硬杀 QEMU** 冷启动同一张盘 `x86-final-coldboot.log`：key 仍为 43 B；
  `x86-final-coldboot-ssh2.out` 显示只清理上一轮 stale socket，
  `backend started`、health 200；`x86-cold4-mcp.out` 里 `mcp.tsv` 35 B、
  `tools/list` 11,988 B、`workspace_list` 200/75 B（`[]`）；`/usr/bin/cb`
  指向 `/opt/agentos/custombrowser/bin/cb`，`python3` 不存在。
- 旧盘专门验证了 0 B key 的恢复：`x86-cold2-*` / `x86-cold3-*` 记录
  `browser profile key invalid (0B)` 后备份并重初始化，health、MCP 均恢复。
- 产物 sha256 在 `build/e316-evidence/SHA256SUMS.txt`（p2
  `1166110e...`、initrd `48cfb070...`、ISO `7ff20191...`）。未 push、未发版。

E317 补 arm64 的 E316 验收，并按同一份代码重发 v1.0.0 双架构资产。E316 只在 x86
上重跑，README/账本当时明确写着“arm64 仍是 E315 产物”；本轮先交叉编译含
`cb_serve_spawn()` 的 arm64 PID1，再用 `12-arm64-image.sh` 重建 p2 314 MB、initrd
11 MB、直接启动 UEFI 盘 1.9 GB，并用 `07→08→16` 重打 arm64 安装 ISO
513,839,104 B（sha256 `5f2b81c2...`）。arm64 全新 8G 空盘经 ISO 内
`/boot/install` 资产安装：`AGO_INSTALL=auto AGO_INSTALL_FORCE=1
AGO_INSTALL_REBOOT=0 AGO_INSTALL_SRC=/dev/sr0`，7.5 s 写 8191 MB，`装机: 成功`
后切到 `/dev/vda2`；SSH 读到 key 43 B、`cb health` 200，`cbmcpd pid=190`、
`cbserve: pid=194`，`cb` 仍解析到 `/opt/agentos/custombrowser/bin/cb` 且 guest
没有 python3。

随后**硬杀 QEMU** 冷启动同一张盘：`custombrowser.db.key` 仍为 43 B；
`/var/agent/cbserve.log` 新增 `removing stale backend socket`，后端自动重启，
冷启动后约 40 s `cb health` 200，没有执行手工 `cb serve`。MCP
`initialize` 200/335 B、`tools/list` 200/11,988 B、`workspace_list` 200/75 B
（`[]`）；同一轮还直接启动发布 qcow2，x86_64/arm64 首启均 key 43 B、health
200、`cbserve.log` 为 `backend started`。冷启动前 10 s 是 `cb serve` 对上一轮
stale socket 的 health 等待，之后才是 arm64 CEF 启动；这是就绪时延，不是启动
失败，进程最终由 PID1 拉起到可用状态。

v1.0.0 重发资产（`build/e317-release/`，双架构各 5 件 + 分架构 SHA256）：
x86_64 ISO 415,436,800 B、img.gz 346,319,460 B、qcow2 342,884,352 B；
aarch64 ISO 513,839,104 B、img.gz 350,823,418 B、qcow2 353,566,720 B。
双架构 `root.squashfs` 分别为 298,844,160 B / 329,252,864 B；完整哈希见
`build/e317-release/x86/SHA256SUMS.txt` 与
`build/e317-release/arm64/SHA256SUMS-aarch64.txt`。本轮未改源码，只同步文档、
重建、验证、推送并重发 Release；远端分支/tag/Release 状态见账本 E317。

E319 修远程 MCP 无 key 的 401：`src/mcp_http.c:read_key()` 原来在 keyfile 为空时
返回 0，调用方仍发 `Authorization: Bearer `（空值）；改为返回 -1，调用方不再发
Authorization。`/mcp add-zenlayer` 的 key 参数改为 `[key]`，`/mcp` 列表对无 key
服务端显示 `key=未配置（匿名）`。双架构 guest 均用 `tests/mcp_http_mock.py --no-auth`
（只接受不带 Authorization 的请求）实测：x86_64 与 aarch64 都得到 `tools n=2`、
`call rc=0`；arm64 安装 ISO 在 8G 空盘上 3.9 s 写 8191 MB。源码提交 `aaa16c1`，
新 annotated tag `2dec8de` 指向该提交，Release 为 E319 重发的 12 件资产；
完整哈希见 `build/e319-release/` 与账本 E319。

### CustomBrowser（内置浏览器）

x86_64 与 arm64 的 CustomBrowser 安装包（用户上传的 `CustomBrowser-linux-*.run`）由
`scripts/11b-custombrowser-full.sh` 解包，铺到 payload 的 `custombrowser/`，再由
`scripts/09-rootfs-squashfs.sh` 装进只读根 `/opt/agentos/custombrowser`；`/usr/bin` 和
`/bin` 下的 `custombrowser`、`custombrowser-headless`、`cb` 是指向该目录的软链。arm64 的
系统运行时由 `scripts/11c-arm64-browser-deps.sh` 从真实 arm64 Ubuntu rootfs 收集，避免
“文件在、CEF 起不来”。

浏览器配置和缓存必须落可写数据盘：`agent-cefclient` 包装器默认把 `HOME` 指向
`/var/agent/cbhome`，并给 CEF 一个私有 Xvfb（`/opt/agentos/bin/Xvfb`），走窗口 X11 +
ANGLE GLX + Mesa `swrast_dri.so` 软件渲染；包装器会过滤后端追加的 `--disable-gpu`、
`--headless` 等参数，并显式设置 `XDG_CACHE_HOME=/var/agent/cbhome/.cache`（只读 squashfs
的 `/root/.cache` 会让 CEF 关闭 GPU 合成，截图纯白或挂住）。`/sh` 子进程会注入
`/opt/agentos/custombrowser/bin`、`/opt/agentos/custombrowser/lib` 和
`/opt/agentos/lib/custombrowser`，并默认 `CUSTOMBROWSER_CEFCLIENT=/opt/agentos/bin/agent-cefclient`。

E302 起 `/sh cb` 不再依赖 python3：`scripts/11b-custombrowser-full.sh` 会把
`scripts/cb-agentos.sh` 装成 `custombrowser/bin/cb`，并把静态 `jq` 1.7.1 放到
`/opt/agentos/bin/jq`。`cb` 的默认数据目录是 `/var/agent/cbhome/.local/share/CustomBrowser`，
只要 `/var/agent` 存在就把 HOME 固定到 `/var/agent/cbhome`；`cb serve` 用 BusyBox 自带的
`setsid` 脱离 TUI 会话，自己拉 Xvfb，不再依赖 `custombrowser-headless` 或 `xvfb-run`。常用命令：

```sh
/sh cb
/sh cb serve
/sh cb create demo
/sh cb start demo http://127.0.0.1:8001/page.html
/sh cb status demo
/sh cb cdp demo
/sh cb stop demo
```

`cb` 的数据目录可用 `CUSTOMBROWSER_DATA_DIR` 覆盖；命令集与原厂 `cb` 一致。

### MCP Gateway（MCPG）

MCPG 是 MCP Streamable HTTP 服务，端点规则为
`https://mcp.ecn.ai/{租户ID}/{提供方}/mcp`，默认鉴权是 `Authorization: Bearer <API_KEY>`；
key 在 AgentOS 侧是**可选**的，不填时按匿名请求发送，不创建 keyfile、不发送 Authorization，
是否放行由服务端决定。租户 ID 是控制台 MCP 网关 URL / 配置里的 `{CID}`（也叫租户 ID），不是 API Key。

```text
/mcp add-zenlayer zg <租户ID> zhipu [API_KEY]
/mcp tools zg
/mcp call zg WebSearch {"search_query":"今天的 AI 新闻","search_engine":"search_std","count":5}
```

`add-zenlayer` 只是拼 URL，key 可省略；其他 MCPG 提供方同理，例如 `bochaai`、`jina`、
`tavily`、`firecrawl`。也可直接加任意远程 MCP：

```text
/mcp add-http <名字> <完整URL> [token]
```

远程 MCP 客户端实现 `initialize → notifications/initialized → tools/list / tools/call`，
处理 `Mcp-Session-Id`、`MCP-Protocol-Version`、SSE `data:` 响应；`/mcp tools` 只列出工具名，
`/mcp call` 返回服务端原始 JSON（含 `content[]`），由上层展示。

### SSH 登录：同一个对话框

root 的登录 shell 是 `/opt/agentos/bin/agentos-tui`，它通过 `/var/agent/tui.sock` 连到 PID1
正在渲染的同一份 `ui_state_t`，所以 SSH 上来看到的是 AgentOS 对话框，不是裸 shell。
`/etc/shells` 同时登记 `/bin/sh` 和 `/opt/agentos/bin/agentos-tui`，否则 dropbear 会以
“invalid shell” 直接拒绝登录。

镜像**不预置固定的客户端公钥**，安装器在写盘前给一次 SSH 公钥设置机会：

- 交互安装显示 `1=粘贴 / 2=URL / 3=跳过`，10 秒不选自动跳过；
- 无人值守可用内核参数 / 环境变量 `AGO_SSH_KEY_FILE=<介质上的公钥文件>` 或
  `AGO_SSH_KEY_URL=<http(s) URL>`；`AGO_SSH_KEY_SKIP=1` 明确跳过；
- 公钥写到目标盘 p1 的 `/agentos-ssh/authorized_keys`，首次启动复制到
  `/root/.ssh/authorized_keys`（`/root/.ssh` 是指向 `/var/agent/ssh` 的符号链接）；
- 重装时 p1 的新公钥会覆盖旧 key；明确跳过注入时首启会删除旧 key，回到仅密码登录；
- 没有注入公钥时仍可登录：root 默认密码 `agentos`。预制的 `raw/qcow2` 里没有
  `authorized_keys`，首次登录后请立刻执行 `passwd` 改密。

`authorized_keys` 放在可写数据分区，squashfs 只读也不影响新增公钥；dropbear 以
“密码 + 公钥”模式监听 22 端口。

终端输入 `/` 会列出内置命令候选，↑/↓ 选择，Tab 或回车补全、再回车执行；候选条打开时
Tab 补选中项/唯一匹配/最长公共前缀，普通文本里 Tab 不入行。输入 `/ `（斜杠后一个空格）
则把后面的内容当普通聊天文本，不走命令分发。退格按 UTF-8 码点删除，方向键和退格由
`agentos_tui` 的 raw 终端原样转发给 PID1。`ssh host 'cmd'` / `scp` 走 `-c` 分支回退 `/bin/sh -c`，
不破坏远端运维脚本。

### Agent 自身命令 skill

`/skill show agentos` 会读取 AgentOS 内置命令总览（`skills/agentos.md`，随 payload 安装到
`/opt/agentos/share/skills/agentos.md`，首次读取时落到 `/var/agent/skills/agentos.md`）。
它列出了所有 `RUN:` 可调用的自身命令、AIG/MCPG 配置方式、MCP 工具“先 tools 再 call”的顺序，
以及密钥与配置的持久化位置。`/skill list` 也会显示 `agentos`。

MCP 工具目前**不会自动挂进模型工具表**；agent 需要先 `RUN: /mcp tools <server>` 发现工具名，
再 `RUN: /mcp call <server> <tool> {...}` 调用。`/skill show agentos` 是给 agent 看的，
不是自动注入 system prompt。
