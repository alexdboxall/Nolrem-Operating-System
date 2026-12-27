
#override this by using TARGET=... when calling make
TARGET=x86

ROOT_BUILD_DIR = ./build
BUILD_DRIVER_SOURCE_DIR = $(ROOT_BUILD_DIR)/drvsrc
BUILD_APP_SOURCE_DIR = $(ROOT_BUILD_DIR)/appsrc
BUILD_SOURCE_DIR = $(ROOT_BUILD_DIR)/source
BUILD_OUTPUT_DIR = $(ROOT_BUILD_DIR)/output
KERNEL_DIR = ./kernel
DRIVER_DIR = ./drivers/$(TARGET)
BOOTLOADER_DIR = ./boot/$(TARGET)
COMMON_DRIVER_DIR = ./drivers/common
APP_DIR = ./applications
FREESTANDING_LIBC_DIR = ./libc/common
LIBC_MAKEFILE_DIR = ./libc/$(TARGET)
SYSROOT = ./sysroot
SYSROOT_STATIC = ./sysroot_static

SUBDIRS := 

# Extra defines for the kernel, e.g.  make KERNEL_DEFINES="-DKE_LOG_MUTE=1 -DKE_LOG_DIVISOR=1"  (see core/log.c and
# include/prof.h; do a clean build after changing them, as make doesn't notice).
KERNEL_DEFINES =

debug_compile:
	$(MAKE) -C $(BUILD_SOURCE_DIR) CPPDEFINES="$(KERNEL_DEFINES)"
	
release_compile:
#	rm -r $(BUILD_SOURCE_DIR)/test/internal
	$(MAKE) -C $(BUILD_SOURCE_DIR) CPPDEFINES="-DNDEBUG $(KERNEL_DEFINES)"
	# we can't set LINKER_STRIP=-s, as it removes .symtab and .strtab, which we need
	
common_header:
	/usr/bin/find $(KERNEL_DIR) -type f -name '*.o' -delete
	/usr/bin/find ./libc -type f -name '*.o' -delete
	rm -r $(ROOT_BUILD_DIR) || true
	rm -r $(SYSROOT)/System || true
	mkdir $(SYSROOT)/System
	cp -r $(SYSROOT_STATIC)/* $(SYSROOT)
	mkdir $(ROOT_BUILD_DIR)
	mkdir $(BUILD_SOURCE_DIR)
	mkdir $(BUILD_OUTPUT_DIR)
	cp -r $(KERNEL_DIR)/* $(BUILD_SOURCE_DIR)
	rm -r $(BUILD_SOURCE_DIR)/arch
	mkdir $(BUILD_SOURCE_DIR)/machine
	cp -r $(KERNEL_DIR)/arch/$(TARGET)/* $(BUILD_SOURCE_DIR)/machine
	rm -r $(BUILD_SOURCE_DIR)/machine/include
	cp -r $(KERNEL_DIR)/arch/$(TARGET)/include/* $(BUILD_SOURCE_DIR)/machine
	cp -r $(FREESTANDING_LIBC_DIR)/* $(BUILD_SOURCE_DIR)/
	

common_footer:
	cp $(BUILD_SOURCE_DIR)/kernel.exe $(BUILD_OUTPUT_DIR)/kernel.exe
	cp $(BUILD_SOURCE_DIR)/kernel.map $(BUILD_OUTPUT_DIR)/kernel.map
	objdump -drwC -Mintel $(BUILD_OUTPUT_DIR)/kernel.exe >> $(BUILD_OUTPUT_DIR)/disassembly.txt
	/Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-strip --discard-all $(BUILD_OUTPUT_DIR)/KERNEL.EXE
	python3.15 tools/elf_symhash.py $(BUILD_OUTPUT_DIR)/KERNEL.EXE -o $(BUILD_OUTPUT_DIR)/kernel.sym
	/Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-strip --strip-unneeded $(BUILD_OUTPUT_DIR)/KERNEL.EXE
# The compiler leaves 4 NOPs at the start of each 'indirect' function; this makes them one 4 byte NOP (see the script).
	python3.15 tools/patch_indirect.py $(BUILD_OUTPUT_DIR)/KERNEL.EXE
	nasm $(BOOTLOADER_DIR)/bootloader.s -o bootloader.bin
	rm $(BUILD_OUTPUT_DIR)/drivers/TEMPLATE.SYS || true
	rm $(BUILD_OUTPUT_DIR)/applications/TEMPLATE.EXE || true
	cp -r $(BUILD_OUTPUT_DIR)/drivers/* $(SYSROOT)/SYSTEM || true
	cp -r $(BUILD_OUTPUT_DIR)/applications/* $(SYSROOT)/SYSTEM || true
	cp $(BUILD_OUTPUT_DIR)/kernel.exe $(SYSROOT)/SYSTEM
	cp $(BUILD_OUTPUT_DIR)/kernel.sym $(SYSROOT)/SYSTEM

	dd if=/dev/zero of=$(BUILD_OUTPUT_DIR)/floppy.img bs=512 count=2880
	mformat -i $(BUILD_OUTPUT_DIR)/floppy.img -f 1440 -B bootloader.bin ::
# SYSTEM needs to be the first thing in the root directory
	mmd -i $(BUILD_OUTPUT_DIR)/floppy.img ::/SYSTEM
	mcopy -i $(BUILD_OUTPUT_DIR)/floppy.img -s $(SYSROOT)/* ::/

#	gcc ./tools/mkdemofs.cpp -o ./tools/mkdemofs
#	chmod 777 ./tools/mkdemofs
#	./tools/mkdemofs 64 $(SYSROOT)/System/bios.sys $(SYSROOT) $(BUILD_OUTPUT_DIR)/disk.bin bootloader.bin
#	head -c 1474560 $(BUILD_OUTPUT_DIR)/disk.bin >> $(BUILD_OUTPUT_DIR)/floppy.img


app_header:
	mkdir $(BUILD_APP_SOURCE_DIR)
	mkdir $(BUILD_OUTPUT_DIR)/applications
	cp -r $(APP_DIR)/* $(BUILD_APP_SOURCE_DIR)

app_all:
	for dir in $(wildcard ./$(BUILD_APP_SOURCE_DIR)/*/.); do \
        $(MAKE) -C $$dir build; \
    done
	
driver_header:
	mkdir $(BUILD_DRIVER_SOURCE_DIR)
	mkdir $(BUILD_DRIVER_SOURCE_DIR)/drivers
	mkdir $(BUILD_OUTPUT_DIR)/drivers
	cp -r $(DRIVER_DIR)/* $(BUILD_DRIVER_SOURCE_DIR)/drivers || true
	cp -r $(COMMON_DRIVER_DIR)/* $(BUILD_DRIVER_SOURCE_DIR)/drivers || true

# Drivers must be compiled with the same defines as the kernel (osrelease sets this to -DNDEBUG), or the layout of
# shared structures differs: struct obj_header has an extra signature field unless NDEBUG, which moves every field
# of every object (struct file, struct vnode, ...) that the driver is handed.
DRIVER_CPPDEFINES =

driver_all:
	for dir in $(wildcard ./$(BUILD_DRIVER_SOURCE_DIR)/drivers/*/.); do \
        $(MAKE) -C $$dir build CPPDEFINES="$(DRIVER_CPPDEFINES)"; \
    done

# Every driver is compressed with tools/cpz.py (a page at a time, so the loader can decompress it as it pages it in) and
# keeps its .SYS name: the module loader goes by the signature at the start of the file, not by the extension.
# This has to be after everything that wants to read the plain files (the drivers' own Makefiles disassemble and strip
# them as they build), and is skipped for a file that already is compressed. 'make DRIVER_COMPRESS=0 ...' leaves them plain.
#
# How long it takes is up to the settings (none of them change the format, the same loader reads all of them):
#   CPZ_EFFORT  0 is fast and about 1% bigger than 1; 1 does a search for the best dictionaries (several times slower);
#               2 searches harder still.
#   CPZ_JOBS    pages encoded at once; 0 is one per CPU core.
#   CPZ_CACHE   where every page's result is kept, so a driver (or just the pages of it) that hasn't changed since the
#               last build costs nothing. It is safe to delete, and is not in build/ so that 'make clean' doesn't lose it.
DRIVER_COMPRESS = 1
CPZ_EFFORT = 0
CPZ_JOBS = 0
CPZ_CACHE = .cpzcache
CPZ = python3.15 tools/cpz.py compress

# The same, for every driver. It has to be before they are compressed, as it changes the plain file.
driver_patch:
	for f in $(BUILD_OUTPUT_DIR)/drivers/*.SYS; do \
        [ -e "$$f" ] || continue; \
        if [ "`head -c 3 $$f`" = "CPZ" ]; then continue; fi; \
        python3.15 tools/patch_indirect.py $$f || exit 1; \
    done

driver_compress:
	if [ "$(DRIVER_COMPRESS)" != "0" ]; then \
        for f in $(BUILD_OUTPUT_DIR)/drivers/*.SYS; do \
            [ -e "$$f" ] || continue; \
            if [ "`head -c 3 $$f`" = "CPZ" ]; then continue; fi; \
            $(CPZ) $$f $$f.cpz --effort $(CPZ_EFFORT) -j $(CPZ_JOBS) --cache $(CPZ_CACHE) --quiet || exit 1; \
            mv -f $$f.cpz $$f || exit 1; \
        done; \
    fi

bootloader:
	./boot/build.sh
	
cstdlib:
#	$(MAKE) -C $(LIBC_MAKEFILE_DIR)

applications: #app_header app_all
drivers: driver_header driver_all driver_patch driver_compress
osrelease: DRIVER_CPPDEFINES = -DNDEBUG
osrelease: common_header release_compile bootloader cstdlib drivers applications common_footer
osdebug:   common_header debug_compile   bootloader cstdlib drivers applications common_footer

#osrelease: common_header release_compile cstdlib drivers applications common_footer
#osdebug: common_header debug_compile cstdlib drivers applications common_footer
