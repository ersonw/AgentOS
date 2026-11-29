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
scripts/   01-rootfs / 02-payload / 03-image / 04-run-qemu
font/      生成产物（不入库）
```

## 构建

```bash
make font        # 生成位图字体（需 DejaVuSansMono + 文鼎 gbsn00lp）
make ime         # 生成拼音表（418 音节 / 4632 字）
make demo        # 无头渲染一帧 → build/ui.png
make abi         # 越权 50 例 + 审计重放（验收口径见 docs/PRODUCT_REQUIREMENTS_LEDGER.md）
make init        # PID1
```

## 装机

```bash
scripts/01-rootfs.sh   # debootstrap bookworm minbase + 发行版内核
scripts/02-payload.sh  # /opt/agentos/{bin,share}
scripts/03-image.sh    # ext4 镜像（M1）；M6 换五分区 GPT
scripts/04-run-qemu.sh # QEMU 启动 + 串口日志 + VGA 截图
```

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
