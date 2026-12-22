#include <machine/x86.h>
#include <machine/config.h>

uint64_t x86GetPageFaultProgressHash(struct x86_regs* r, size_t cr2) {
    /* Everything that the instruction (or the loop around it) could be counting in: the same state is the same fault. */
    size_t values[10];
    values[0] = cr2;
    values[1] = r->eip;
    values[2] = r->ecx;
    values[3] = r->esi;
    values[4] = r->edi;
    values[5] = r->eax;
    values[6] = r->ebx;
    values[7] = r->edx;
    values[8] = r->ebp;
    values[9] = r->eflags;

    uint64_t hash = 0x9e3779b9U;                    // 32-bit golden ratio
    for (size_t i = 0; i < 10; ++i) {
        hash ^= (uint64_t)values[i];
        hash = (hash << 13) | (hash >> 51);         // 64-bit rotate left by 13
        hash = hash * 0x85ebca6bU + 0xc2b2ae35U;    // Murmur3 32-bit constants
    }
    hash ^= hash >> 33;
    return hash;
}