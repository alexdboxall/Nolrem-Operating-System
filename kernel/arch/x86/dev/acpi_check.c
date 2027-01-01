#include <machine/x86.h>
#include <log.h>
#include <timeconv.h>
#include <arch.h>
#include <phys.h>

struct __attribute__((packed)) rsdp_v1 {
    char signature[8];      // "RSD PTR "
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_address;
};

struct __attribute__((packed)) rsdp_v2 {
    struct rsdp_v1 v1;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t extended_checksum;
    uint8_t reserved[3];
};

static bool x86ValidateRsdp(const void* ptr) {
    const uint8_t *bytes = (const uint8_t*) ptr;
    const struct rsdp_v1 *v1 = (const struct rsdp_v1*) ptr;

    const char sig[8] = {'R', 'S', 'D', ' ', 'P', 'T', 'R', ' '};
    for (int i = 0; i < 8; i++) {
        if (v1->signature[i] != sig[i]) {
            return false;
        }
    }

    uint8_t sum = 0;
    for (size_t i = 0; i < sizeof(struct rsdp_v1); i++) {
        sum += bytes[i];
    }
    if (sum != 0) {
        return false;
    }

    if (v1->revision >= 2) {
        sum = 0;
        for (size_t i = 0; i < sizeof(struct rsdp_v2); i++) {
            sum += bytes[i];
        }
        if (sum != 0) {
            return false;
        }
    }

    return true;
}

static bool x86ScanRangeForRsdp(uintptr_t start, uintptr_t end) {
    for (uintptr_t addr = start; addr < end; addr += 16) {
        const void* candidate = (const void*) addr;
        if (x86ValidateRsdp(candidate)) {
            return true;
        }
    }
    return false;
}

bool x86CheckAcpiExists(void) {
    uint16_t ebda_seg = *(const uint16_t *) (ARCH_KRNL_MAPPING_BASE + 0x040E);
    size_t ebda_addr = ((size_t) ebda_seg) << 4;

    /* If parts of low memory doesn't exist (i.e. <640KiB RAM), 
     * then heaven help us. */
    if (ebda_addr >= 0x80000 && ebda_addr < 0xA0000) {
        bool rsdp = x86ScanRangeForRsdp(ARCH_KRNL_MAPPING_BASE + ebda_addr, ARCH_KRNL_MAPPING_BASE + ebda_addr + 0x400);
        if (rsdp) {
            return true;
        }
    }

    return x86ScanRangeForRsdp(ARCH_KRNL_MAPPING_BASE + 0x000E0000, ARCH_KRNL_MAPPING_BASE + 0x00100000);
}
