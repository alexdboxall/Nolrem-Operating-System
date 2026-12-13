#include <common.h>
#include <machine/x86.h>

export uint8_t ArchPciReadBAR8(size_t bar) {
    if (bar & 1) {
        return inb(bar & ~3);
    } else {
        return *((uint8_t*) (bar & ~15));
    }
}

export uint16_t ArchPciReadBAR16(size_t bar) {
    if (bar & 1) {
        return inw(bar & ~3);
    } else {
        return *((uint16_t*) (bar & ~15));
    }
}

export uint32_t ArchPciReadBAR32(size_t bar) {
    if (bar & 1) {
        return inl(bar & ~3);
    } else {
        return *((uint32_t*) (bar & ~15));
    }
}

export void ArchPciWriteBAR8(size_t bar, uint8_t data) {
    if (bar & 1) {
        outb(bar & ~3, data);
    } else {
        *((uint8_t*) (bar & ~15)) = data;
    }
}

export void ArchPciWriteBAR16(size_t bar, uint16_t data) {
    if (bar & 1) {
        outw(bar & ~3, data);
    } else {
        *((uint16_t*) (bar & ~15)) = data;
    }
}

export void ArchPciWriteBAR32(size_t bar, uint32_t data) {
    if (bar & 1) {
        outl(bar & ~3, data);
    } else {
        *((uint32_t*) (bar & ~15)) = data;
    }
}

