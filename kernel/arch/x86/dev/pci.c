#include <common.h>
#include <machine/x86.h>
#include <machine/pci.h>
#include <assert.h>
#include <errno.h>
#include <spinlock.h>

static struct spinlock pci_port_lock;

static inline uint32_t ArchPciReadConfigGetPrecomputedBase(uint8_t bus, uint8_t slot, uint8_t func) {
    uint32_t lbus  = (uint32_t)bus;
    uint32_t lslot = (uint32_t)slot;
    uint32_t lfunc = (uint32_t)func;
    uint32_t address = (uint32_t)((lbus << 16) | (lslot << 11) |
              (lfunc << 8) | ((uint32_t)0x80000000));
    return address;
}

static inline uint32_t ArchPciReadConfigU32PrecomputedBase(uint32_t base, uint8_t offset) {
    assert((offset & 3) == 0);
    KeAcquireSpinlock(&pci_port_lock);
    outl(0xCF8, base | offset);
    uint32_t retv = inl(0xCFC);
    KeReleaseSpinlock(&pci_port_lock);
    return retv;
}

export uint32_t ArchPciReadConfigU32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    if (func >= 8)  return -1;
    if (slot >= 32) return -1;
    if (offset & 3) return -1;
    return ArchPciReadConfigU32PrecomputedBase(
        ArchPciReadConfigGetPrecomputedBase(bus, slot, func), offset
    );
}

export int ArchPciReadCommonHeader(struct pci_common_header_fields* out, uint8_t bus, uint8_t slot, uint8_t func) {
    if (func >= 8)  return EINVAL;
    if (slot >= 32) return EINVAL;

    uint32_t base = ArchPciReadConfigGetPrecomputedBase(bus, slot, func);

    uint32_t off0 = ArchPciReadConfigU32PrecomputedBase(base, 0x00);
    if (off0 == 0xFFFFFFFFU) {
        /* "No device" */
        return ENODEV;
    }
    out->vendor_id = off0 & 0xFFFF;
    out->device_id = off0 >> 16;

    uint32_t off4 = ArchPciReadConfigU32PrecomputedBase(base, 0x04);
    out->command = off4 & 0xFFFF;
    out->status = off4 >> 16;

    uint32_t off8 = ArchPciReadConfigU32PrecomputedBase(base, 0x08);
    out->revision_id = off8 & 0xFF;
    out->prog_if = (off8 >> 8) & 0xFF;
    out->sub_class = (off8 >> 16) & 0xFF;
    out->class_code = (off8 >> 24) & 0xFF;

    uint32_t offC = ArchPciReadConfigU32PrecomputedBase(base, 0x0C);
    out->cache_line_size = offC & 0xFF;
    out->latency_timer = (offC >> 8) & 0xFF;
    uint8_t header_type = (offC >> 16) & 0xFF;      /* full 8 bits */
    out->header_type = header_type & 0x7F;
    out->bist = (offC >> 24) & 0xFF;

    out->multi_function = !!(header_type & 0x80);

    return 0;
}

export int ArchPciReadHeader0(struct pci_header_0_fields* out, uint8_t bus, uint8_t slot, uint8_t func) {
    uint32_t base = ArchPciReadConfigGetPrecomputedBase(bus, slot, func);

    out->bar[0] = ArchPciReadConfigU32PrecomputedBase(base, 0x10);
    out->bar[1] = ArchPciReadConfigU32PrecomputedBase(base, 0x14);
    out->bar[2] = ArchPciReadConfigU32PrecomputedBase(base, 0x18);
    out->bar[3] = ArchPciReadConfigU32PrecomputedBase(base, 0x1C);
    out->bar[4] = ArchPciReadConfigU32PrecomputedBase(base, 0x20);
    out->bar[5] = ArchPciReadConfigU32PrecomputedBase(base, 0x24);
    out->cardbus_cis_ptr = ArchPciReadConfigU32PrecomputedBase(base, 0x28);
    
    uint32_t off28 = ArchPciReadConfigU32PrecomputedBase(base, 0x2C);
    out->subsystem_vendor_id = off28 & 0xFFFF;
    out->subsystem_id = off28 >> 16;

    out->expansion_rom_base_addr = ArchPciReadConfigU32PrecomputedBase(base, 0x30);
    out->capabilities_ptr = ArchPciReadConfigU32PrecomputedBase(base, 0x34) & 0xFF;

    /* 0x38 is reserved */

    uint32_t off3C = ArchPciReadConfigU32PrecomputedBase(base, 0x3C);
    out->interrupt_line = off3C & 0xFF;
    out->interrupt_pin = (off3C >> 8) & 0xFF;
    out->min_grant = (off3C >> 16) & 0xFF;
    out->max_latency = (off3C >> 24) & 0xFF;

    return 0;
}

/* TODO: need to map these into virtual memory... */

export uint8_t ArchPciReadBAR8(size_t bar, size_t offset) {
    if (bar & 1) {
        return inb((bar & ~3) + offset);
    } else {
        return *((volatile uint8_t*) ((bar & ~15) + offset));
    }
}

export uint16_t ArchPciReadBAR16(size_t bar, size_t offset) {
    if (bar & 1) {
        return inw((bar & ~3) + offset);
    } else {
        return *((volatile uint16_t*) ((bar & ~15) + offset));
    }
}

export uint32_t ArchPciReadBAR32(size_t bar, size_t offset) {
    if (bar & 1) {
        return inl((bar & ~3) + offset);
    } else {
        return *((volatile uint32_t*) ((bar & ~15) + offset));
    }
}

export void ArchPciWriteBAR8(size_t bar, size_t offset, uint8_t data) {
    if (bar & 1) {
        outb((bar & ~3) + offset, data);
    } else {
        *((volatile uint8_t*) ((bar & ~15) + offset)) = data;
    }
}

export void ArchPciWriteBAR16(size_t bar, size_t offset, uint16_t data) {
    if (bar & 1) {
        outw((bar & ~3) + offset, data);
    } else {
        *((volatile uint16_t*) ((bar & ~15) + offset)) = data;
    }
}

export void ArchPciWriteBAR32(size_t bar, size_t offset, uint32_t data) {
    if (bar & 1) {
        outl((bar & ~3) + offset, data);
    } else {
        *((volatile uint32_t*) ((bar & ~15) + offset)) = data;
    }
}

void ArchInitPci(void) {
    InitSpinlock(&pci_port_lock);   
}
