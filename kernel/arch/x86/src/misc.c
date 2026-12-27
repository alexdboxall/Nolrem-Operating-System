
#include <common.h>

export userexec void ArchUserIndicateSpinLoop(void) {
    asm volatile("pause");
}

export void ArchIndicateSpinLoop(void) {
    asm volatile("pause");
}

void ArchIdle(void) {
    asm volatile("hlt");
}
