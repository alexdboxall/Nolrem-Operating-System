
#include <common.h>
#include <log.h>
#include <arch.h>
#include <thread.h>
#include <machine/x86.h>
#include <interrupt.h>
#include <vmm.h>
#include <prof.h>
#include <syscall.h>
#include <scheduler.h>
#include <errno.h>
#include <panic.h>

#define ISR_SYSTEM_CALL         96
#define ISR_RETURN_HIGHSIDE     97
#define ISR_PAGE_FAULT          14
#define ISR_DEVICE_NOT_AVAILABLE 7
#define ISR_CONTROL_PROTECTION  21
#define ISR_NMI                 2
#define ISR_INVALID_OP          6
#define ISR_DIV_ERR             0

__attribute__((always_inline)) inline bool ArchAreInterruptsEnabled(void) {
    unsigned long flags;
    asm volatile ( "pushf\n\t"
                   "pop %0"
                   : "=g"(flags) );
    return flags & (1 << 9);
}

__attribute__((always_inline)) inline void ArchEnableInterrupts(void) {
    asm volatile ("sti" ::: "memory");
}

__attribute__((always_inline)) inline void ArchDisableInterrupts(void) {
    asm volatile ("cli" ::: "memory");
}

static void x86HandleInterruptProper(struct x86_regs* r) {
    int num = r->int_no;

    if (num == ISR_SYSTEM_CALL) {
        r->eax = KePerformSystemCall(r->useresp, r->eax, r->edx, r->ecx, r->ebx, r->esi);
        return;
    }

    if (num == ISR_RETURN_HIGHSIDE) {
        /* 
         * This gate is callable from user mode, so check that this is the end of
         * a low side call that we made: from user mode, and with one pending. 
         * If not, there is no kernel stack to resume to, and resuming would jump
         * onto whatever `kernel_stack_top` happens to be.
         */
        struct thread* thr = KeGetCurrentThread();
        if ((r->cs & 3) != 3 || thr->low_side_recursion_count == 0) {
            r->eax = EACCES;
            return;
        }
        thr->low_side_result = (int) r->eax;

        /* Doesn't return here: it returns from the ArchCallOnLowSide. */
        ArchResumeHighSide(thr);
        return;
    }

    if (num == ISR_PAGE_FAULT) {
        size_t cr2 = x86GetCr2();
        int reason = 0;
        if (r->err_code & 1) reason |= PF_PRESENT;
        if (r->err_code & 2) reason |= PF_WRITE;
        if (r->err_code & 4) reason |= PF_USER;
        /* Bit 3 is a reserved bit set in a table entry. The one for an instruction fetch (with NX) is bit 4. */
        if (r->err_code & 16) reason |= PF_FETCH;

        uint64_t progress_hash = x86GetPageFaultProgressHash(r, cr2);

        KeLogPrintf("Page fault: EIP 0x%X\n", r->eip);
        KeLogPrintf("            CR2 0x%X\n", cr2);
        KeLogPrintf("         REASON 0x%X\n", reason);
        KeLogPrintf("     PROGRESS-L 0x%X\n", (uint32_t) (progress_hash >> 0));
        KeLogPrintf("     PROGRESS-H 0x%X\n", (uint32_t) (progress_hash >> 32));

        PROF(pf_b, cr2, reason);
        KeHandlePageFault(cr2, reason, progress_hash, r->eip);
        PROF(pf_e, cr2, reason);
        return;
    }

    if (num == ISR_DEVICE_NOT_AVAILABLE) {
        /*
         * The CPU's way of saying that a thread has used the FPU or SIMD registers when its state isn't in them
         * (CR0.TS), or that there is no FPU (CR0.EM). If it's the first of those, it's dealt with and the
         * instruction is run again. If not, it falls through to being an exception that has no recovery.
         */
        if (KeHandleFpuUnavailable((r->cs & 3) == 0)) {
            return;
        }
    }

    if (num == ISR_CONTROL_PROTECTION) {
        /* 
         * The error code says which (3 is an indirect branch that didn't land on an ENDBR, so EIP is the place
         * that it landed). Interrupts are off, and there is no way to carry on from this.
         */
        KeLogPrintf("Control protection fault: EIP 0x%X, error code 0x%X\n", r->eip, r->err_code);
        KePanic(PANIC_CONTROL_PROTECTION);
    }

    if (num < PIC_IRQ_BASE) {
        KeLogPrintf("Interrupt %d\nEIP = 0x%X", num, r->eip);
        while (true) {
            ;
        }
    }
    
    if (num >= PIC_IRQ_BASE && num < PIC_IRQ_BASE + 16) {
        /*
         * Held across the end of the interrupt, so that a thread switch that the handler asks for (the timer waking a thread that
         * should take over, say) waits until the PIC has been told that it is over. Otherwise it is done inside the handler, and
         * the interrupt is not acknowledged until the thread that was switched away from is next run: if what took over never
         * blocks, that is never, and no more interrupts of that kind (or lower priority) come, the timer included.
         */
        KeAcquireScheduler();
        KeHandleInterrupt(num - PIC_IRQ_BASE, r);
        x86SendPicEoi(num);
        KeReleaseScheduler();
    }

    KeProcessIrqPostMessage();    
}

static bool x86IsInterruptFromUserspace(struct x86_regs* r) {
    return (r->cs & 3) == 3;
}

void x86HandleInterrupt(struct x86_regs* r) {
    bool user = x86IsInterruptFromUserspace(r);
    if (user) {
        ArchFlushBranchPredictor();
    }
    x86HandleInterruptProper(r);
    if (user) {
        ArchFlushBranchPredictor();
    }
}
