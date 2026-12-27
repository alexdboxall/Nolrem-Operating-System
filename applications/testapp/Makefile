# TESTAPP.EXE: a program for usermode that only exists to be loaded by the tests of the module loader (kernel/test/corekrnl/
# test_usermodules.c). Built by the top level Makefile ('make applications'), which copies applications/ to build/appsrc/ and
# runs 'make build' in each folder, so the paths are relative to build/appsrc/testapp.
#
# A program is linked with userapp.ld, which puts it at 4MiB (ARCH_USER_APP_BASE), where the kernel always loads it. It needs
# what its libraries are called (NEEDS), as a driver does. It has no stack protector, as that is the kernel's (see testlib's Makefile).


DRIVER_NAME = TESTAPP.EXE

# What this module is called to others, and what it needs (the loader finds a dependency by this name, which is the
# name of the file without its extension). The kernel is always there, so it is not listed.
MODULE_NAME = TESTAPP
NEEDS = TESTLIB

CC = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc
AS = nasm
STRIP = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-strip
FAKE_CROSS_COMPILER = -m32 -march=i486 -I"." -I"../../source/include" -I"../../source" -I"../../../common"

# -fvisibility=internal: only what is marked 'export' can be found by anyone else (that is InitDriver()).
# -fno-jump-tables: a switch that the compiler makes a table for is an indirect jump into the middle of the function, where
# there is no room for the ENDBR that indirect branch tracking would want (see the 'indirect' macro in common.h).
COMPILE_FLAGS = -fno-jump-tables -fno-stack-protector -fvisibility=internal -c -Os -fomit-frame-pointer -fno-strict-aliasing -fno-asynchronous-unwind-tables -fno-pic -fcf-protection=none -DCOMPILE_KERNEL -Wall -Wextra -Wpedantic -Werror -Wcast-align=strict -Wpointer-arith -fmax-errors=5 -std=gnu2x -ffreestanding $(FAKE_CROSS_COMPILER)

# The entry point is InitDriver(). The linker script is the same one that the other drivers use.
LINK_FLAGS = -m32 -Wl,-Map=driver.map -Wl,-shared -Wl,-e,TestAppStart -Wl,--build-id=none -Wl,-z,notext -Wl,-z,noexecstack -g -shared -nostartfiles -nostdlib -lgcc

CSOURCES = $(filter-out test/%, $(wildcard *.c) $(wildcard */*.c) $(wildcard */*/*.c) $(wildcard */*/*/*.c))
COBJECTS = $(patsubst %.c, %.o, $(CSOURCES))
ASMOBJECTS = $(patsubst %.s, %.oo, $(wildcard *.s) $(wildcard */*.s) $(wildcard */*/*.s) $(wildcard */*/*/*.s))

NEEDED_STUBS = $(patsubst %, lib%.so, $(NEEDS))

build: $(COBJECTS) $(ASMOBJECTS) $(NEEDED_STUBS)
	$(CC) -T ../../source/machine/userapp.ld -o $(DRIVER_NAME) $(COBJECTS) $(ASMOBJECTS) -Wl,--no-as-needed $(patsubst %, ./%, $(NEEDED_STUBS)) $(LINK_FLAGS) $(LINKER_STRIP)
	objdump -dRrwC -Mintel $(DRIVER_NAME) >> disassembly.txt
# The linker makes the internal symbols local, which are still in .symtab, and the kernel reads that to find what a
# driver has (for every symbol that isn't hidden). So this leaves only what is exported.
	$(STRIP) --discard-all $(DRIVER_NAME)
	cp $(DRIVER_NAME) ../../output/applications

# A module that uses another one is linked against an empty shared object with that module's name, which does nothing
# except make the linker write "needs CLIPDRAW" in the file. (Linking against the real file would make the linker
# route calls through a PLT, and the kernel only relocates what is in .rel.dyn.) The symbols that it uses stay
# undefined, and are found in the module when it is loaded, as the kernel's are.
lib%.so:
	echo "" | $(CC) -x c -m32 -c -o stub_$*.o -
	$(CC) -m32 -shared -nostdlib -nostartfiles -Wl,-shared -Wl,-z,notext -Wl,-soname,$* -o $@ stub_$*.o

%.o: %.c
	$(CC) $(CPPDEFINES) $(COMPILE_FLAGS) $^ -o $@
	rm $^

%.oo: %.s
	$(AS) -felf32 $^ -o $@
	rm $^
