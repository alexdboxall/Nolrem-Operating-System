
DRIVER_NAME = ACPI.SYS

CC = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc
AS = nasm
STRIP = /Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-strip
FAKE_CROSS_COMPILER = -m32 -march=i486 -I"." -I"../../../source/include" -I"../../../source" -I"../../../../common"

# -fvisibility=internal: only what is marked 'export' can be found by anyone else (that is InitDriver()).
# -fno-jump-tables: a switch that the compiler makes a table for is an indirect jump into the middle of the function, where
# there is no room for the ENDBR that indirect branch tracking would want (see the 'indirect' macro in common.h).
COMPILE_FLAGS = -fno-jump-tables -Wno-unused-parameter -fstack-protector-strong -fvisibility=internal -c -Os -fomit-frame-pointer -fno-strict-aliasing -fno-asynchronous-unwind-tables -fno-pic -fcf-protection=none -DCOMPILE_KERNEL -Wall -Wextra -Wpedantic -Wcast-align=strict -Wpointer-arith -fmax-errors=5 -std=gnu2x -ffreestanding $(FAKE_CROSS_COMPILER)

# The entry point is InitDriver(). The linker script is the same one that the other drivers use.
LINK_FLAGS = -m32 -Wl,-Map=driver.map -Wl,-shared -Wl,-e,InitDriver -Wl,--build-id=none -Wl,-z,notext -Wl,-z,noexecstack -g -shared -nostartfiles -nostdlib -lgcc

CSOURCES = $(filter-out test/%, $(wildcard *.c) $(wildcard */*.c) $(wildcard */*/*.c) $(wildcard */*/*/*.c))
COBJECTS = $(patsubst %.c, %.o, $(CSOURCES))
ASMOBJECTS = $(patsubst %.s, %.oo, $(wildcard *.s) $(wildcard */*.s) $(wildcard */*/*.s) $(wildcard */*/*/*.s))

build: $(COBJECTS) $(ASMOBJECTS)
	$(CC) -T ../../../source/machine/driver.ld -o $(DRIVER_NAME) $^ $(LINK_FLAGS) $(LINKER_STRIP)
	objdump -dRrwC -Mintel $(DRIVER_NAME) >> disassembly.txt
# The linker makes the internal symbols local, which are still in .symtab, and the kernel reads that to find what a
# driver has (for every symbol that isn't hidden). So this leaves only what is exported.
	$(STRIP) --discard-all $(DRIVER_NAME)
	cp $(DRIVER_NAME) ../../../output/drivers

%.o: %.c
	$(CC) $(CPPDEFINES) $(COMPILE_FLAGS) $^ -o $@
	rm $^

%.oo: %.s
	$(AS) -felf32 $^ -o $@
	rm $^
