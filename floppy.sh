
make osdebug
# python3.15 tools/goofyfdcfix.py build/output/floppy.img
qemu-system-i386 -cpu 486 -m 64M -audiodev coreaudio,id=audio0 -machine pcspk-audiodev=audio0 -monitor stdio -fda build/output/floppy.img -serial file:log.txt -rtc base=localtime -d guest_errors,cpu_reset 

read -p "Press Enter to continue" </dev/tty