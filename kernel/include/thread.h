#pragma once

#include <obj.h>

struct sem;

#define THREAD_STATE_RUNNING    0
#define THREAD_STATE_READY      1
#define THREAD_STATE_BLOCKED    2
#define THREAD_STATE_TERMINATED 3

#define PRIORITY_MAX            0
#define PRIORITY_HIGH           10
#define PRIORITY_NORMAL         128
#define PRIORITY_LOW            240
#define PRIORITY_IDLE           255

#define TF_DELAY_TERMINATE      (1 << 0)
#define TF_MARKED_TERMINATION   (1 << 1)

struct thread {
    struct obj_header hdr;

    /* This data starts at offset 8 into the `struct thread`. 
     * Platform specific data relies on this. */
    size_t kernel_stack_top __attribute__ ((aligned(8)));
    size_t stack_pointer;
    struct vas* vas;
    size_t kernel_stack_size;
    size_t kernel_stack_base;    /* kernel_stack_top can move on kernel -> user -> kernel nesting (winproc support), this is the actual base, and with kernel_stack_size can give the original top */
    size_t user_stack_base;
    size_t recent_user_stack;   /* user's esp on system call entry. used to allow nested user -> kernel -> user, so that it uses the most recent u stack, not the top */
    uint16_t low_side_recursion_count : 5;
    uint16_t state                    : 3;
    uint16_t idling                   : 1;
    uint16_t saved_interrupt_enabled  : 1;
    uint16_t flags                    : 6;
    int8_t quanta;
    uint8_t priority;
    uint64_t total_time;
    uint32_t time_since_last_quanta_charge;
    int block_return_val;
    struct thread* next_ready;
    struct thread* next_waiting_sem;
    struct thread* next_waiting_timer;
    void* waiting_sem_or_clot;
    uint64_t wakeup_time_ns;
    uint32_t affinity_bitmask;
    uint32_t irq_disable_counter;
    uint64_t last_time_scheduled;
    int last_error;
};

struct thread* KeCreateThreadEx(struct vas* vas, void(*entry)(void*), void* context, size_t kstack_size);
struct thread* KeCreateThread(struct vas* vas, void(*entry)(void*), void* context);
uint8_t KeGetThreadPriority(struct thread* thr);
void KeSetThreadPriority(struct thread* thr, uint8_t priority);

size_t KeGetCurrentThreadKernelStackRemaining(void);

struct thread* KeGetCurrentThread(void);
void KeBlockThread(void);
void KeUnblockThread(struct thread* thr, int retv);

void KeInitThread();

/* 
 * Can be used for the kernel side of system calls (or elsewhere), to ensure we 
 * don't get terminated in between allocating an object and registering it to
 * the process.
 */
void KeStartDelayTermination(void);
void KeEndDelayTermination(void);
