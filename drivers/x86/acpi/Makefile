
DRIVER_NAME = ACPI.SYS

CC = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc
AS = nasm
STRIP = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-strip
NM = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-nm
OBJCOPY = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-objcopy
FAKE_CROSS_COMPILER = -m32 -march=i486 -I"." -I"../../../source/include" -I"../../../source" -I"../../../../common"

# -fvisibility=internal: only what is marked 'export' can be found by anyone else (that is InitDriver()).
# -fno-jump-tables: a switch that the compiler makes a table for is an indirect jump into the middle of the function, where
# there is no room for the ENDBR that indirect branch tracking would want (see the 'indirect' macro in common.h).
COMPILE_FLAGS = -DCOMPILE_DRIVER -fno-jump-tables -Wno-unused-parameter -fstack-protector-strong -fvisibility=internal -c -Oz -fomit-frame-pointer -fno-strict-aliasing -fno-asynchronous-unwind-tables -fno-pic -fcf-protection=none -DCOMPILE_KERNEL -Wall -Wextra -Wpedantic -Wcast-align=strict -Wpointer-arith -fmax-errors=5 -std=gnu2x -ffreestanding $(FAKE_CROSS_COMPILER)

# The entry point is InitDriver(). The linker script is the same one that the other drivers use.
# -Bsymbolic: a call (or a pointer) to one of this module's own functions or variables is fixed when it is linked, and not
# left as a relocation that the loader has to look up in this module again. Other modules still find what it exports.
LINK_FLAGS = -m32 -Wl,-Map=driver.map -Wl,-shared -Wl,-Bsymbolic -Wl,-e,InitDriver -Wl,--build-id=none -Wl,-z,notext -Wl,-z,noexecstack -g -shared -nostartfiles -nostdlib -lgcc

CSOURCES = $(filter-out test/%, $(wildcard *.c) $(wildcard */*.c) $(wildcard */*/*.c) $(wildcard */*/*/*.c))
COBJECTS = $(patsubst %.c, %.o, $(CSOURCES))
ASMOBJECTS = $(patsubst %.s, %.oo, $(wildcard *.s) $(wildcard */*.s) $(wildcard */*/*.s) $(wildcard */*/*/*.s))

# Nearly all of ACPICA is run on the worker thread or on one that waits for it, never from an interrupt handler or with
# interrupts off or a spinlock held (os.c and worker.c have the details), so a page of it can be read in when it is needed,
# and all of it is marked pageable: .text goes to .pageable, and the read only data (and the strings) to .pageablerodata,
# which is where driver.ld collects what is not locked in memory. It is done to the object files of ACPICA, and not with the
# macro in its source, so that it needs no changes to what is ACPICA's, and an update of it needs none either. The glue (the
# files in this directory) uses the macros, as the rest of the system does, and what is in it that has to stay in memory
# (what runs from the interrupt, and what the first part of a thread is) does not have it.
PAGEABLE_RENAMES = --rename-section .text=.pageable \
	--rename-section .text.unlikely=.pageable \
	--rename-section .rodata=.pageablerodata \
	--rename-section .rodata.str1.1=.pageablerodata.str1.1 \
	--rename-section .rodata.str1.4=.pageablerodata.str1.4 \
	--rename-section .rodata.cst4=.pageablerodata.cst4 \
	--rename-section .rodata.cst8=.pageablerodata.cst8 \
	--rename-section .rodata.cst16=.pageablerodata.cst16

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
	$(if $(findstring acpica/,$@),$(OBJCOPY) $(PAGEABLE_RENAMES) $@)

%.oo: %.s
	$(AS) -felf32 $^ -o $@
	rm $^
