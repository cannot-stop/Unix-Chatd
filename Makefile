# unix-chatd 工程 Makefile
# 目标平台: Ubuntu / Debian (gcc + pthread + ncurses)
#
#   make            编译全部可执行文件到 bin/
#   make run-thread 以 epoll+线程池 模式启动服务端
#   make clean      清理

CC      ?= gcc
CFLAGS  := -std=gnu99 -O2 -g -Wall -Wextra -Wno-unused-parameter -pthread -Iinclude
LDFLAGS := -pthread

BUILD   := build
BIN     := bin

# ---- 检测 ncurses 是否可用（决定了 chatclient 是否有图形界面）----
HAVE_NCURSES := $(shell printf '\043include <ncurses.h>\n' | $(CC) -E -x c - > /dev/null 2>&1 && echo yes)
ifeq ($(HAVE_NCURSES),yes)
  CFLAGS += -DHAVE_NCURSES
  NCURSES_LIBS := $(shell pkg-config --libs ncursesw 2>/dev/null || pkg-config --libs ncurses 2>/dev/null || echo -lncurses)
else
  NCURSES_LIBS :=
endif

SERVER_SRC := src/main.c src/common.c src/room.c src/conn_pool.c src/thread_pool.c \
              src/epoll_core.c src/mode_thread.c src/mode_sync.c src/mode_prefork.c \
              src/mode_procpool.c

SERVER_OBJ := $(patsubst src/%.c,$(BUILD)/%.o,$(SERVER_SRC))
COMMON_OBJ := $(BUILD)/common.o
CLIENT_OBJ := $(BUILD)/chatclient.o

.PHONY: all clean run-thread run-sync run-prefork run-procpool test

all: $(BIN)/chatserver $(BIN)/chatclient $(BIN)/chatbatch $(BIN)/loadtest

$(BUILD)/%.o: src/%.c
	@mkdir -p $(BUILD)
	@echo "  CC  $<"
	@$(CC) $(CFLAGS) -c $< -o $@

$(BIN)/chatserver: $(SERVER_OBJ)
	@mkdir -p $(BIN)
	@echo "  LD  $@"
	@$(CC) $(LDFLAGS) $^ -o $@

$(BIN)/chatclient: $(CLIENT_OBJ) $(COMMON_OBJ)
	@mkdir -p $(BIN)
	@echo "  LD  $@  (ncurses: $(if $(NCURSES_LIBS),yes,no))"
	@$(CC) $(LDFLAGS) $^ -o $@ $(NCURSES_LIBS)

$(BIN)/chatbatch: $(BUILD)/chatbatch.o $(COMMON_OBJ)
	@mkdir -p $(BIN)
	@echo "  LD  $@"
	@$(CC) $(LDFLAGS) $^ -o $@

$(BIN)/loadtest: $(BUILD)/loadtest.o $(COMMON_OBJ)
	@mkdir -p $(BIN)
	@echo "  LD  $@"
	@$(CC) $(LDFLAGS) $^ -o $@

run-thread: $(BIN)/chatserver
	$(BIN)/chatserver --mode=thread --port 9000 --threads 4 --pool 128

run-sync: $(BIN)/chatserver
	$(BIN)/chatserver --mode=sync --port 9000 --pool 128

run-prefork: $(BIN)/chatserver
	$(BIN)/chatserver --mode=prefork --port 9000 --workers 4 --threads 2

run-procpool: $(BIN)/chatserver
	$(BIN)/chatserver --mode=procpool --port 9000 --workers 4 --threads 2

test: all
	./test/test.sh

clean:
	@rm -rf $(BUILD) $(BIN)
	@echo "已清理 build/ 与 bin/"
