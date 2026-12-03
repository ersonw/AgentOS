# AgentOS — 构建入口
# 目标：font / ime / demo / abi / init / test / clean
CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=c99
CPPFLAGS ?= -D_GNU_SOURCE
LDFLAGS ?=

SRC := src/fb.c src/font.c src/ui.c src/ime.c src/audit.c src/agent.c src/hw.c src/input.c src/log.c src/cursor.c src/datapart.c src/net.c src/engine.c src/install.c src/apps.c src/remote.c src/update.c src/sched.c src/mcp.c src/mcp_http.c src/cdp.c src/mem.c src/ws.c src/tasks.c src/tool.c src/tui.c
HDR := src/agentos.h src/ui.h src/engine.h src/hw.h src/input.h src/install.h src/tasks.h src/tool.h
BUILD := build

TTF_LATIN ?= /usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf
TTF_CJK   ?= /usr/share/fonts/truetype/arphic-gbsn00lp/gbsn00lp.ttf
PY ?= python3

.PHONY: all font ime demo abi init test clean

all: init demo abi

font: font/latin8x16.fnt font/cjk16.fnt

font/latin8x16.fnt: tools/mkfont.py
	@mkdir -p font
	$(PY) tools/mkfont.py --ttf $(TTF_LATIN) --cell 8x16 --size 12 --ranges 0x20-0x7E \
	  --out $@ --dx 0 --dy 1 --threshold 60

font/cjk16.fnt: tools/mkfont.py
	@mkdir -p font
	$(PY) tools/mkfont.py --ttf $(TTF_CJK) --cell 16x16 --size 15 \
	  --ranges 0x2000-0x27BF,0x3000-0x303F,0x4E00-0x9FA5,0xFF00-0xFF5E \
	  --out $@ --dx 0 --dy 0 --threshold 64

font/pinyin.tsv: tools/mkpinyin.py font/pinyin.txt
	$(PY) tools/mkpinyin.py --in font/pinyin.txt --freq font/charfreq.tsv --out $@

font/pinyin.txt:
	@curl -sL -o $@ https://raw.githubusercontent.com/mozillazg/pinyin-data/master/pinyin.txt

ime: font/pinyin.tsv

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/ui_demo: tests/ui_demo.c $(SRC) $(HDR) | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/ui_demo.c $(SRC) $(LDFLAGS)

$(BUILD)/abi_test: tests/abi_test.c $(SRC) $(HDR) | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/abi_test.c $(SRC) $(LDFLAGS)

$(BUILD)/agent-init: src/init.c $(SRC) $(HDR) | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ src/init.c $(SRC) $(LDFLAGS)

demo: $(BUILD)/ui_demo
	./$(BUILD)/ui_demo font build/ui.ppm
	@convert build/ui.ppm build/ui.png 2>/dev/null && echo "→ build/ui.png" || true

abi: $(BUILD)/abi_test
	./$(BUILD)/abi_test

init: $(BUILD)/agent-init $(BUILD)/agent-init-static $(BUILD)/agentos-tui-static

$(BUILD)/agent-init-static: src/init.c $(SRC) $(HDR) | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) -static -o $@ src/init.c $(SRC) $(LDFLAGS)

$(BUILD)/agentos-tui-static: src/agentos_tui.c | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) -static -o $@ src/agentos_tui.c $(LDFLAGS)

test: abi
	@echo "== init 冒烟（非 PID1 测试模式）=="
	@./$(BUILD)/agent-init 2>&1 | head -12

clean:
	rm -rf $(BUILD)
	rm -f font/*.fnt font/pinyin.tsv
