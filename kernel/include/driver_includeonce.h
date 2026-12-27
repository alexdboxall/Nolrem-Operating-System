#include <common.h>
#include <panic.h>

__attribute__((used)) no_ssp _Noreturn void __stack_chk_fail(void) {
    KePanic(PANIC_STACK_SMASH_PROTECTOR);
}
