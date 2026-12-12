# 拉压台测力探头试跑执行器（Linux ELF）
#
# 两套插件导出同名全局符号 probe_tare / probe_convert；
# 用显式 Build ID 保证两套库来源可被逐笔区分和验证。

CC      ?= gcc
# 注意：部分环境的 /usr/local/bin/cc 是受限包装器，显式使用真实 gcc
ifeq ($(CC),cc)
CC       = gcc
endif
CFLAGS  ?= -O2 -g -Wall -Wextra -std=c11
BUILD_A := aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
BUILD_B := bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb

.PHONY: all clean

all: lib/libprobe_a.so lib/libprobe_b.so bin/probe_worker

lib bin:
	mkdir -p $@

lib/libprobe_a.so: native/probe_a.c native/probe.h | lib
	$(CC) $(CFLAGS) -fPIC -shared -Wl,--build-id=0x$(BUILD_A) \
		-I native -o $@ native/probe_a.c

lib/libprobe_b.so: native/probe_b.c native/probe.h | lib
	$(CC) $(CFLAGS) -fPIC -shared -Wl,--build-id=0x$(BUILD_B) \
		-I native -o $@ native/probe_b.c

bin/probe_worker: native/worker.c | bin
	$(CC) $(CFLAGS) -Wl,--build-id \
		-I native -o $@ native/worker.c -ldl

clean:
	rm -rf lib bin
