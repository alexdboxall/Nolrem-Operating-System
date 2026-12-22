
#include "acpi.h"
#include <common.h>
#include <log.h>
#include <stdint.h>
#include <machine/x86.h>

static pageable bool HasCorrectParity(uint8_t val) {
    /*
     * The simple boot flag needs odd parity.
     */
    bool odd = false;
    for (int i = 0; i < 8; ++i) {
        if (val & 1) {
            odd ^= 1;
        }
        val >>= 1;
    }
    return odd;
}

indirect export pageable void InitSimpleBootFlag(void) {
    ACPI_TABLE_HEADER* sbf;
    ACPI_STATUS res = AcpiGetTable("BOOT", 1, &sbf);
    if (res == AE_OK) {
        KeLogPrintf("`BOOT` table for simple boot flag is at 0x%X\n", sbf);

        uint8_t cmos_addr = ((uint8_t*) sbf)[36];
        uint8_t byte = x86ReadCmos(cmos_addr);

        if (byte & 0b01110000) {
            KeLogPrintf("Simple boot flag has reserved bits set...\n");
            
        } else if (!HasCorrectParity(byte)) {
            KeLogPrintf("Simple boot flag has invalid parity...\n");

        } else {
            /*
             * Set boot as successful, disable diagostics, give OS control of
             * the display, and mark as PnP compatibile.
             */
            byte &= ~(2 | 4 | 8);      // 2=BOOTING, 4=DIAG, 8=SCREEN
            byte |= 1;                 // 1=PNP
            if (!HasCorrectParity(byte)) {
                byte ^= 0x80;
            }

            KeLogPrintf("Setting simple boot flag to 0x%X...\n", byte);
            x86WriteCmos(cmos_addr, byte);
        }
    }
}