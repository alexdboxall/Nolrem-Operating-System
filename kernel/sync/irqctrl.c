#include <common.h>
#include <arch.h>
#include <cpu.h>
#include <panic.h>
#include <log.h>
#include <interrupt.h>

/*
 * Turning the interrupts off, in a way that nests.
 *
 * Each CPU has a count (irq_disable_counter) of the things that are holding its interrupts off, and the interrupts
 * are on if and only if it is 0. Anything that is not code that has called KeAcquireIrqPrevent() can have the
 * interrupts off only because it is counted too:
 *      - the kernel starting up (the count starts at 1, and KeInitKernel() releases it);
 *      - an interrupt, exception or system call, which the CPU enters with them off (InterruptCommonHandler adds 1 on
 *        the way in and takes it off on the way out, and ArchResumeHighSide does it for the frame it abandons);
 *      - a new thread (it starts at 2, which KeBeginNewThread() releases);
 *      - the idle loop, which sets the count to 0 for as long as the interrupts are on (KeOpenIrqsForIdle()).
 * The count is swapped with the thread, in KeSwitchToThread(), as is each thing that it counts.
 *
 * Since the count is all that there is, nothing has to look at the interrupt flag, or remember what it was to put it
 * back. No other code may use cli, sti or popf (the ones in the assembly that enters and leaves the kernel, and the idle
 * loop's, are covered above), and nothing may leave them different from how it found them.
 *
 * In debug builds the flag is checked against the count, so one that doesn't do that is found when it happens, rather
 * than as a hang when the interrupts never come back on, or a race when they come on in the middle of something.
 */

#ifndef NDEBUG
/*
 * The panic, and the log that comes before it, take locks, which would fail the same checks (and so go round forever) if
 * the count were still wrong. So it is made to agree with the flag (off) first: it is the panic that matters.
 */
static __attribute__((noreturn)) void KeDebugIrqCountPanic(const char* what, bool irqs_were_on, uint32_t count) {
    ArchDisableInterrupts();
    KeGetCpu()->irq_disable_counter = 1;
    KeLogPrintf("%s: interrupts were %s with irq_disable_counter at %d\n", what, irqs_were_on ? "on" : "off", (int) count);
    KePanic(PANIC_FUCK_ME);
    while (true) {
        ;
    }
}
#endif

export __attribute__((always_inline)) inline void KeAcquireIrqPrevent(void) {
#ifndef NDEBUG
    bool were_irqs_on = ArchAreInterruptsEnabled();
#endif
    ArchDisableInterrupts();
    struct cpu_data* cpu = KeGetCpu();
#ifndef NDEBUG
    if (were_irqs_on != (cpu->irq_disable_counter == 0)) {
        KeDebugIrqCountPanic("KeAcquireIrqPrevent", were_irqs_on, cpu->irq_disable_counter);
    }
#endif
    cpu->irq_disable_counter++;
#ifndef NDEBUG
    if (cpu->irq_disable_counter == 0) {
        KeDebugIrqCountPanic("KeAcquireIrqPrevent (overflow)", false, 0);
    }
#endif
}

export __attribute__((always_inline)) inline void KeReleaseIrqPrevent(void) {
    struct cpu_data* cpu = KeGetCpu();
#ifndef NDEBUG
    if (cpu->irq_disable_counter == 0) {
        KeDebugIrqCountPanic("KeReleaseIrqPrevent (underflow)", ArchAreInterruptsEnabled(), 0);
    }
    if (ArchAreInterruptsEnabled()) {
        KeDebugIrqCountPanic("KeReleaseIrqPrevent", true, cpu->irq_disable_counter);
    }
#endif
    if (--cpu->irq_disable_counter == 0) {
        ArchEnableInterrupts();
    }
}

/*
 * For the idle loop: it turns the interrupts on while the CPU waits for something to run, even though the thread that it
 * is running on (and whatever it holds) is counted. The count is put to 0 for the time that they are on, so that anything
 * that an interrupt does sees what is true, and then put back. Both are called with the interrupts off, and the second
 * is given what the first returned.
 */
uint32_t KeOpenIrqsForIdle(void) {
    struct cpu_data* cpu = KeGetCpu();
    uint32_t held = cpu->irq_disable_counter;
    cpu->irq_disable_counter = 0;
    ArchEnableInterrupts();
    return held;
}

void KeCloseIrqsAfterIdle(uint32_t held) {
    ArchDisableInterrupts();
    KeGetCpu()->irq_disable_counter = held;
}
