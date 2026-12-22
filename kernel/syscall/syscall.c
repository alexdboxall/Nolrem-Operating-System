#include <common.h>
#include <syscall.h>
#include <errno.h>
#include <thread.h>
#include <scheduler.h>

struct syscall_range {
    const ke_syscall_handler_t* table;
    size_t count;
};

static struct syscall_range syscall_ranges[SYSCALL_NUM_RANGES];

export pageable int KeRegisterSyscallRange(int range, const ke_syscall_handler_t* table, size_t count) {
    if (range < 0 || range >= SYSCALL_NUM_RANGES || table == NULL || count > SYSCALL_RANGE_SIZE) {
        return EINVAL;
    }
    if (syscall_ranges[range].table != NULL) {
        return EEXIST;
    }
    syscall_ranges[range].count = count;
    syscall_ranges[range].table = table;
    return 0;
}

#define KE_SYSCALL_ENTRY(name)  [SYS_##name - SYSCALL_BASE(SYSCALL_RANGE_KE)] = Sys##name,

static const ke_syscall_handler_t ke_syscall_table[] = {
    KE_SYSCALLS(KE_SYSCALL_ENTRY)
};

pageable void KeInitSyscalls(void) {
    KeRegisterSyscallRange(SYSCALL_RANGE_KE, ke_syscall_table,
                           sizeof(ke_syscall_table) / sizeof(ke_syscall_table[0]));
}

size_t KePerformSystemCall(size_t user_esp, size_t call, size_t a, size_t b, size_t c, size_t d) {
    /* 
     * So that if this system call involves the kernel calling down to a user func (e.g. a winproc), 
     * the user mode call starts where the user left off, instead of overwriting it from the top of
     * the frame.
    */
    struct thread* thr = KeGetCurrentThread();

    /* Most calls will be well inside the top page and this does nothing. */
    int res = KeEnsureKernelStack(2048);
    if (res != 0) {
        return res;
    }

    /*
     * Put it back afterwards. If this call ends up running user code (a winproc), 
     * that code can make system calls of its own, which set this to deeper in the 
     * stack. If it were left there, then the next call down to user code from
     * the same outer system call would start from the deeper position, and so
     * on, using up the user stack a bit more each time.
     */
    size_t saved_user_stack = thr->recent_user_stack;
    thr->recent_user_stack = user_esp;

    size_t retv = ENOSYS;
    size_t range = call >> SYSCALL_RANGE_BITS;
    size_t index = call & (SYSCALL_RANGE_SIZE - 1);
    if (range < SYSCALL_NUM_RANGES) {
        const struct syscall_range* r = &syscall_ranges[range];
        if (r->table != NULL && index < r->count && r->table[index] != NULL) {
            KeChargeToFromNow(CHARGE_TO_KERNEL, NULL, true);
            retv = r->table[index](a, b, c, d);
            KeChargeToFromNow(CHARGE_TO_CURRENT, NULL, true);
        }
    }

    thr->recent_user_stack = saved_user_stack;
    KeTrimKernelStack();    
    return retv;
}
