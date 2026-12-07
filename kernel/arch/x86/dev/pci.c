#include <common.h>
#include <machine/x86.h>

uint8_t ArchPciReadBAR8(size_t bar) {
    if (bar & 1) {
        return inb(bar & ~3);
    } else {
        return *((uint8_t*) (bar & ~15));
    }
}

uint16_t ArchPciReadBAR16(size_t bar) {
    if (bar & 1) {
        return inw(bar & ~3);
    } else {
        return *((uint16_t*) (bar & ~15));
    }
}

uint32_t ArchPciReadBAR32(size_t bar) {
    if (bar & 1) {
        return inl(bar & ~3);
    } else {
        return *((uint32_t*) (bar & ~15));
    }
}

void ArchPciWriteBAR8(size_t bar, uint8_t data) {
    if (bar & 1) {
        return outb(bar & ~3, data);
    } else {
        *((uint8_t*) (bar & ~15)) = data;
    }
}

void ArchPciWriteBAR16(size_t bar, uint16_t data) {
    if (bar & 1) {
        return outw(bar & ~3, data);
    } else {
        *((uint16_t*) (bar & ~15)) = data;
    }
}

void ArchPciWriteBAR32(size_t bar, uint32_t data) {
    if (bar & 1) {
        return outl(bar & ~3, data);
    } else {
        *((uint32_t*) (bar & ~15)) = data;
    }
}

