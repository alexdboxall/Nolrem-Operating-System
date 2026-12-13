#include <common.h>
#include <elf.h>
#include <arch.h>

/*
 * `mode` is the type of the relocation in the ELF file (R_386_...). The arithmetic is as in the ELF spec:
 * 
 *   R_386_32        S + A
 *   R_386_PC32      S + A - P       (P is where it is in memory)
 *   R_386_RELATIVE  B + A           (B is where the module is)
 * 
 * and the addend A is what the file has there (REL, not RELA).
 */
bool ArchComputeRelocation(uint8_t mode, size_t S, size_t base, size_t offset, size_t old, size_t* result) {
    switch (mode) {
    case R_386_32:
        *result = DO_386_32(S, old);
        return true;
    case R_386_PC32:
        *result = DO_386_PC32(S, old, base + offset);
        return true;
    case R_386_RELATIVE:
        *result = DO_386_RELATIVE(base, old);
        return true;
    default:
        return false;
    }
}

size_t ArchGetRelocationSize(uint8_t mode) {
    (void) mode;        /* all of them do a whole 32 bit value */
    return 4;
}
