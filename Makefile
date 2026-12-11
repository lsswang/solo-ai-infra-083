CC      ?= gcc
CFLAGS  ?= -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -g -Wall -Wextra -Wpedantic \
           -Wshadow -Wconversion -Wno-sign-conversion -I src
LDFLAGS ?=

SRC = src/stream.c src/gen.c src/ref.c src/berth.c
OBJ = $(SRC:.c=.o)

all: build/bin/dg_tests build/bin/dg_bench build/bin/dg_hazard

build:
	mkdir -p build/bin

$(OBJ): %.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

build/bin/dg_tests: tests/test_main.c $(OBJ) | build
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

build/bin/dg_bench: tests/bench_main.c $(OBJ) | build
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

build/bin/dg_hazard: tests/hazard_demo.c $(OBJ) | build
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

check: all
	./build/bin/dg_tests
	@echo "--- 隐患复现 1：整树解析遇残单崩溃（预期非零退出） ---"
	-./build/bin/dg_hazard tree; echo "exit=$$?"
	@echo "--- 隐患复现 2：边读边放提前泄出篡改品项 ---"
	./build/bin/dg_hazard eager
	@echo "--- 单核性能台 ---"
	taskset -c 0 ./build/bin/dg_bench 2>/dev/null || ./build/bin/dg_bench

clean:
	rm -rf build src/*.o /tmp/dgspool

.PHONY: all check clean
