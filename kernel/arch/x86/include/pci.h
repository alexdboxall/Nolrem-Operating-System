#pragma once

#include <stdint.h>
#include <stddef.h>

struct pci_common_header_fields {
    uint16_t device_id;
    uint16_t vendor_id;
    uint16_t status;
    uint16_t command;
    uint8_t class_code;
    uint8_t sub_class;
    uint8_t prog_if;
    uint8_t revision_id;
    uint8_t bist;
    uint8_t header_type     : 7;    /* NO FLAGS! bit 7 is in `multi_function` */
    uint8_t multi_function  : 1;
    uint8_t latency_timer;
    uint8_t cache_line_size;
}; 

struct pci_header_0_fields {
    uint32_t bar[6];
    uint32_t cardbus_cis_ptr;
    uint16_t subsystem_id;
    uint16_t subsystem_vendor_id;
    uint32_t expansion_rom_base_addr;
    uint8_t capabilities_ptr;
    uint8_t max_latency;
    uint8_t min_grant;
    uint8_t interrupt_pin;
    uint8_t interrupt_line;
};

int ArchPciReadCommonHeader(struct pci_common_header_fields* out, uint8_t bus, uint8_t slot, uint8_t func);
int ArchPciReadHeader0(struct pci_header_0_fields* out, uint8_t bus, uint8_t slot, uint8_t func);
uint8_t ArchPciReadBAR8(size_t bar, size_t offset);
uint16_t ArchPciReadBAR16(size_t bar, size_t offset);
uint32_t ArchPciReadBAR32(size_t bar, size_t offset);
void ArchPciWriteBAR8(size_t bar, size_t offset, uint8_t data);
void ArchPciWriteBAR16(size_t bar, size_t offset, uint16_t data);
void ArchPciWriteBAR32(size_t bar, size_t offset, uint32_t data);

void ArchInitPci(void);
