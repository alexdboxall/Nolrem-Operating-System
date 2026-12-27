#nasm ld/init.s -o ld/init.o -felf32
/Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc -DCOMPILE_BOOTLOADER -c src/init.c -I"include" -I"../../kernel/include" -nostdlib -ffreestanding
/Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc -DCOMPILE_BOOTLOADER -c src/util.c -I"include" -I"../../kernel/include" -nostdlib -ffreestanding
/Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc -DCOMPILE_BOOTLOADER -c src/video.c -I"include" -I"../../kernel/include" -nostdlib -ffreestanding
/Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc -DCOMPILE_BOOTLOADER -c src/printf.c -I"include" -I"../../kernel/include" -nostdlib -ffreestanding
/Users/alex/Desktop/TOS/toolchain/output/bin/i386-elf-gcc -T ld/x86.ld *.o -o ../output/bootload.exe -nostdlib -ffreestanding

rm *.o
