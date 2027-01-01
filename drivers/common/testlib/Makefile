# TESTLIB.SYS: a library for usermode that only exists to be loaded by the tests of the module loader (kernel/test/corekrnl/
# test_usermodules.c) and by TESTAPP.EXE. It has no use otherwise, and nothing needs it: it can be left out of a release.
#
# It is made like USERENV.SYS (and has the same Makefile, bar the names), except that it has no stack protector: that is
# __stack_chk_guard and __stack_chk_fail, which are the kernel's (they are not 'userexec', so usermode doesn't see them).


DRIVER_NAME = TESTLIB.SYS

# What this module is called to others, and what it needs (the loader finds a dependency by this name, which is the
# name of the file without its extension). The kernel is always there, so it is not listed.
MODULE_NAME = TESTLIB
NEEDS = WINMGR

CC = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc
AS = nasm
STRIP = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-strip
NM = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-nm
FAKE_CROSS_COMPILER = -m32 -march=i486 -I"." -I"../../../source/include" -I"../../../source" -I"../../../../common"

# -fvisibility=internal: only what is marked 'export' can be found by anyone else (that is InitDriver()).
# -fno-jump-tables: a switch that the compiler makes a table for is an indirect jump into the middle of the function, where
# there is no room for the ENDBR that indirect branch tracking would want (see the 'indirect' macro in common.h).
COMPILE_FLAGS = -fno-jump-tables -fno-stack-protector -fvisibility=internal -c -Os -fomit-frame-pointer -fno-strict-aliasing -fno-asynchronous-unwind-tables -fno-pic -fcf-protection=none -DCOMPILE_KERNEL -Wall -Wextra -Wpedantic -Werror -Wcast-align=strict -Wpointer-arith -fmax-errors=5 -std=gnu2x -ffreestanding $(FAKE_CROSS_COMPILER)

# The entry point is InitDriver(). The linker script is the same one that the other drivers use.
# -Bsymbolic: a call (or a pointer) to one of this module's own functions or variables is fixed when it is linked, and not
# left as a relocation that the loader has to look up in this module again. Other modules still find what it exports.
LINK_FLAGS = -m32 -Wl,-Map=driver.map -Wl,-shared -Wl,-Bsymbolic -Wl,-e,TestLibEntry -Wl,-soname,$(MODULE_NAME) -Wl,--build-id=none -Wl,-z,notext -Wl,-z,noexecstack -g -shared -nostartfiles -nostdlib -lgcc

CSOURCES = $(filter-out test/%, $(wildcard *.c) $(wildcard */*.c) $(wildcard */*/*.c) $(wildcard */*/*/*.c))
COBJECTS = $(patsubst %.c, %.o, $(CSOURCES))
ASMOBJECTS = $(patsubst %.s, %.oo, $(wildcard *.s) $(wildcard */*.s) $(wildcard */*/*.s) $(wildcard */*/*/*.s))

NEEDED_STUBS = $(patsubst %, lib%.so, $(NEEDS))

build: $(COBJECTS) $(ASMOBJECTS) $(NEEDED_STUBS)
	$(CC) -T ../../../source/machine/userdll.ld -o $(DRIVER_NAME) $(COBJECTS) $(ASMOBJECTS) -Wl,--no-as-needed $(patsubst %, ./%, $(NEEDED_STUBS)) $(LINK_FLAGS) $(LINKER_STRIP)
	objdump -dRrwC -Mintel $(DRIVER_NAME) >> disassembly.txt
# The kernel finds what a module exports (and where its InitDriver() is) in .symtab, not .dynsym, and only counts the
# symbols that are defined and not hidden (the linker makes the internal ones local). So this strips everything else
# from the file: the local symbols, the debug info, and the undefined ones (the functions of the kernel and of other
# modules that this one calls, which the relocations name in .dynsym, and don't need here). What is left in .symtab
# is the export table, so a module that others link to (CLIPDRAW, WINMGR, USERENV) keeps all of it.
	$(STRIP) --strip-all $$($(NM) --defined-only -g $(DRIVER_NAME) | awk '{ printf "--keep-symbol=%s ", $$3 }') $(DRIVER_NAME)
	cp $(DRIVER_NAME) ../../../output/drivers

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
