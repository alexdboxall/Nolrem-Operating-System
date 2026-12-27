#include <stdint.h>
#include <stdlib.h>
#include <csprng.h>
#include <panic.h>
#include <common.h>

export uintptr_t __stack_chk_guard = 0x46e9fb00;

export no_ssp _Noreturn void __stack_chk_fail(void) {
    KePanic(PANIC_STACK_SMASH_PROTECTOR);
}

no_ssp __attribute__((optimize("O0"))) void KeSetStackSmashValue(uintptr_t v) {
    /*
     * We set the low byte of the SSP to be zero. This means if someone has 
     * accidentally forgotten to null-terminate their (buffer alloced) string,
     * and they're doing a read-only operation then instead of going off 
     * endlessly they'll hit the zero in the canary and stop before they read
     * too far.
     * 
     * Obviously if they're modifying this dodgy string they'll hit the canary 
     * and blow up (as we want). 
     */
    __stack_chk_guard = v & ~0xFF;
} 

no_ssp __attribute__((optimize("O0"))) void KeInitStackSmashProtector(void) {
    uintptr_t v = KeNextCsprng();
    KeSetStackSmashValue(v);
}