# CDFS.SYS: ISO 9660 and UDF (read only). Built by the top level Makefile ('make drivers'), which copies this folder to
# build/drvsrc/drivers/cdfs and runs 'make build' in it, so the paths below are relative to that.
#
# Every .c (and .s) below here is part of the driver, except what is in test/ (those are unit tests that are meant
# to be built into something that can run them, they aren't part of the driver).

DRIVER_NAME = CDFS.SYS

CC = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc
AS = nasm
STRIP = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-strip
NM = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-nm
FAKE_CROSS_COMPILER = -m32 -march=i486 -I"." -I"../../../source/include" -I"../../../source" -I"../../../../common"

# -fvisibility=internal: only what is marked 'export' can be found by anyone else (that is InitDriver()).
# -fno-jump-tables: a switch that the compiler makes a table for is an indirect jump into the middle of the function, where
# there is no room for the ENDBR that indirect branch tracking would want (see the 'indirect' macro in common.h).
COMPILE_FLAGS = -fno-jump-tables -fstack-protector-strong -fvisibility=internal -c -Os -fomit-frame-pointer -fno-strict-aliasing -fno-asynchronous-unwind-tables -fno-pic -fcf-protection=none -DCOMPILE_KERNEL -Wall -Wextra -Wpedantic -Werror -Wcast-align=strict -Wpointer-arith -fmax-errors=5 -std=gnu2x -ffreestanding $(FAKE_CROSS_COMPILER)

# The entry point is InitDriver(). The linker script is the same one that the other drivers use.
# -Bsymbolic: a call (or a pointer) to one of this module's own functions or variables is fixed when it is linked, and not
# left as a relocation that the loader has to look up in this module again. Other modules still find what it exports.
LINK_FLAGS = -m32 -Wl,-Map=driver.map -Wl,-shared -Wl,-Bsymbolic -Wl,-e,InitDriver -Wl,--build-id=none -Wl,-z,notext -Wl,-z,noexecstack -g -shared -nostartfiles -nostdlib -lgcc

CSOURCES = $(filter-out test/%, $(wildcard *.c) $(wildcard */*.c) $(wildcard */*/*.c) $(wildcard */*/*/*.c))
COBJECTS = $(patsubst %.c, %.o, $(CSOURCES))
ASMOBJECTS = $(patsubst %.s, %.oo, $(wildcard *.s) $(wildcard */*.s) $(wildcard */*/*.s) $(wildcard */*/*/*.s))

build: $(COBJECTS) $(ASMOBJECTS)
	$(CC) -T ../../../source/machine/driver.ld -o $(DRIVER_NAME) $^ $(LINK_FLAGS) $(LINKER_STRIP)
	objdump -dRrwC -Mintel $(DRIVER_NAME) >> disassembly.txt
# The kernel finds what a module exports (and where its InitDriver() is) in .symtab, not .dynsym, and only counts the
# symbols that are defined and not hidden (the linker makes the internal ones local). So this strips everything else
# from the file: the local symbols, the debug info, and the undefined ones (the functions of the kernel and of other
# modules that this one calls, which the relocations name in .dynsym, and don't need here). What is left in .symtab
# is the export table, so a module that others link to (CLIPDRAW, WINMGR, USERENV) keeps all of it.
	$(STRIP) --strip-all $$($(NM) --defined-only -g $(DRIVER_NAME) | awk '{ printf "--keep-symbol=%s ", $$3 }') $(DRIVER_NAME)
	cp $(DRIVER_NAME) ../../../output/drivers

%.o: %.c
	$(CC) $(CPPDEFINES) $(COMPILE_FLAGS) $^ -o $@
	rm $^

%.oo: %.s
	$(AS) -felf32 $^ -o $@
	rm $^
