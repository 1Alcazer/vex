CC      ?= clang
CFLAGS  ?= -O3 -march=armv8.1-a -Wall -Wextra -Werror=implicit-function-declaration -Iinclude -fPIC
LDFLAGS ?= -lm -lpthread

CORE_SRCS = src/arena.c src/bigint.c src/vm.c src/jit_arm64.c src/elf_arm64.c \
            src/lexer.c src/compiler.c src/math_rlvr.c src/vex_exec.c src/rlvr.c
ASM_SRCS  = src/vm_arm64.S

all: build/vex build/libvex.so

build:
	mkdir -p build

build/vex: $(CORE_SRCS) $(ASM_SRCS) src/main.c include/vex.h include/vex_opcodes.h | build
	$(CC) $(CFLAGS) $(CORE_SRCS) $(ASM_SRCS) src/main.c -o build/vex $(LDFLAGS)
	strip build/vex

build/libvex.so: $(CORE_SRCS) $(ASM_SRCS) include/vex.h include/vex_opcodes.h | build
	$(CC) $(CFLAGS) -shared $(CORE_SRCS) $(ASM_SRCS) -o build/libvex.so $(LDFLAGS)
	strip build/libvex.so

size: all
	ls -lh build/vex build/libvex.so

clean:
	rm -rf build

.PHONY: all clean size
