
CC = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc
AS = nasm
FAKE_CROSS_COMPILER = -m32 -march=i486 -I"." -Iinclude -I"../../common" -Imachine/include -Iinclude/openlibm
# -fno-jump-tables: a switch that the compiler makes a table for is an indirect jump into the middle of the function, where
# there is no room for the ENDBR that indirect branch tracking would want (see the 'indirect' macro in common.h).
COMPILE_FLAGS = -fno-jump-tables -c -Os -flto -fipa-icf -fstack-protector-strong -std=gnu2x -fvisibility=hidden -ftree-tail-merge -fipa-pta -ffunction-sections -fno-strict-aliasing -DCOMPILE_KERNEL -Wall -Wextra -Wpedantic -Werror -Wcast-align=strict -Wpointer-arith -fmax-errors=5 -ffreestanding $(FAKE_CROSS_COMPILER) -fno-align-functions -fomit-frame-pointer 
#-flto 
#-finstrument-functions

LINK_FLAGS = -fuse-ld=gold -fvisibility=hidden -march=i486 -Wl,--icf=all -Wl,-flto -Wl,-X -Wl,-Map=kernel.map -nostartfiles -nostdlib -lgcc  

# Set by the higher level Makefile before calling us - changes depending on whether we are compiling the debug or release build
LINKER_STRIP = 
CPPDEFINES = 

COBJECTS = $(patsubst %.c, %.o, $(wildcard *.c) $(wildcard */*.c) $(wildcard */*/*.c) $(wildcard */*/*/*.c) $(wildcard */*/*/*/*.c) $(wildcard **/*.c))
OBJCOBJECTS = $(patsubst %.m, %.oj, $(wildcard *.m) $(wildcard */*.m) $(wildcard */*/*.m) $(wildcard */*/*/*.m) $(wildcard */*/*/*/*.m) $(wildcard **/*.m))
ASMOBJECTS = $(patsubst %.s, %.oo, $(wildcard *.s) $(wildcard */*.s) $(wildcard */*/*.s) $(wildcard */*/*/*.s) $(wildcard **/*.s))

oskernel: $(COBJECTS) $(OBJCOBJECTS) $(ASMOBJECTS)
	python3.15 machine/cpu/vectors.py
	$(AS) -felf32 vectors.s -o vectors.o
	$(CC) -T machine/linker.ld -o KERNEL.EXE $^ vectors.o $(LINK_FLAGS) $(LINKER_STRIP)
	rm vectors.*
	rm Makefile

%.o: %.c
	$(CC) -lc $(CPPDEFINES) $(COMPILE_FLAGS) $^ -o $@ 
	rm $^

%.oj: %.m
	$(CC) -lobjc -Wno-objc-root-class $(CPPDEFINES) $(COMPILE_FLAGS) -Wno-cast-align $^ -o $@ 
	rm $^

%.oo: %.s
	$(AS) -felf32 $^ -o $@ 
	rm $^
