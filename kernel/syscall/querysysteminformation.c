#include <common.h>
#include <arch.h>
#include <cpu.h>
#include <phys.h>
#include <string.h>
#include <transfer.h>
#include <syscall.h>
#include <usersys.h>
#include <scheduler.h>
#include <timer.h>

/* Every type's answer is built here and then copied out, so the user's buffer is
 * only touched by the one transfer. */
union sysinfo_data {
    uint32_t u32;
    uint64_t u64;
    struct memory_info memory;
    struct cpu_times cpu_times;
};

indirect static pageable void KeSysinfoCpuCount(union sysinfo_data* data) {
    data->u32 = (uint32_t) KeGetNumActiveCpus();
}

indirect static pageable void KeSysinfoCpuSpeed(union sysinfo_data* data) {
    data->u32 = ArchGetCpuSpeed();
}

indirect static pageable void KeSysinfoPerformanceCounter(union sysinfo_data* data) {
    data->u64 = ArchGetPerformanceCounter();
}

indirect static pageable void KeSysinfoPerformanceFrequency(union sysinfo_data* data) {
    data->u64 = ArchGetPerformanceCounterFrequency();
}

indirect static pageable void KeSysinfoMemory(union sysinfo_data* data) {
    data->memory.total = KeGetTotalMemory();
    data->memory.free = KeGetFreeMemory();
    data->memory.available = KeGetFreeMemoryIfDiscarded();
    data->memory.page_size = PAGE_SIZE;
    data->memory.installed = KeGetInstalledMemory();
}

indirect static pageable void KeSysinfoCpuTimes(union sysinfo_data* data) {
    /* The idle and system times are read first, so that anything charged to them is also in `time_since_boot`. */
    data->cpu_times.idle = KeGetTimeSpentInIdle();
    data->cpu_times.system = KeGetTimeSpentInSystem();
    data->cpu_times.num_cpus = (uint64_t) KeGetNumActiveCpus();
    data->cpu_times.time_since_boot = KeGetTimeSinceBoot();
}

/*
 * One row per type. To add a type, put it here and in usersys.h (and in the
 * union above if it needs a new kind of result), and nothing else changes.
 *
 * `extensible` types are structs that may get new fields on the end. They can be
 * asked for with a buffer that is smaller than the current struct (as a program
 * built before the new field was added will), and the kernel fills in as much as
 * there is room for. For any other type the buffer must be big enough.
 */
struct sysinfo_type {
    size_t size;
    bool extensible;
    void (*fill)(union sysinfo_data*);
};

static const struct sysinfo_type sysinfo_types[] = {
    [SYSINFO_CPU_COUNT]             = { sizeof(uint32_t),           false, KeSysinfoCpuCount },
    [SYSINFO_CPU_SPEED]             = { sizeof(uint32_t),           false, KeSysinfoCpuSpeed },
    [SYSINFO_PERFORMANCE_COUNTER]   = { sizeof(uint64_t),           false, KeSysinfoPerformanceCounter },
    [SYSINFO_PERFORMANCE_FREQUENCY] = { sizeof(uint64_t),           false, KeSysinfoPerformanceFrequency },
    [SYSINFO_MEMORY]                = { sizeof(struct memory_info), true,  KeSysinfoMemory },
    [SYSINFO_CPU_TIMES]             = { sizeof(struct cpu_times),   true,  KeSysinfoCpuTimes },
};

#define NUM_SYSINFO_TYPES   (sizeof(sysinfo_types) / sizeof(sysinfo_types[0]))

static_assert(sizeof(union sysinfo_data) >= sizeof(struct memory_info), "union too small");
static_assert(sizeof(union sysinfo_data) >= sizeof(struct cpu_times), "union too small");

/*
 * EINVAL for a type that doesn't exist, ENOBUFS for a buffer that is too small.
 * (The size is checked before anything is written, so a failure writes nothing.)
 */
static_assert(sizeof(union sysinfo_data) <= KE_SYSINFO_BUFFER_SIZE, "KE_SYSINFO_BUFFER_SIZE is too small");

/*
 * The kernel's side of it: the same checks (and errors) as the system call, but the answer is made in `data` (which has
 * to be KE_SYSINFO_BUFFER_SIZE bytes) and its length put in `size_out`. The system call copies that to the user.
 */
export pageable int KeGetSystemInformation(size_t type, void* buffer, size_t out_size, size_t* size_out) {
    union sysinfo_data* data = buffer;
    if (type == 0 || type >= NUM_SYSINFO_TYPES || sysinfo_types[type].fill == NULL) {
        return EINVAL;
    }
    const struct sysinfo_type* info = &sysinfo_types[type];

    if (out_size == 0) {
        return EINVAL;
    }
    if (out_size < info->size && !info->extensible) {
        return ENOBUFS;
    }

    memset(data, 0, sizeof(*data));
    info->fill(data);
    *size_out = info->size;
    return 0;
}

indirect pageable size_t SysQuerySystemInformation(size_t type, size_t out_ptr, size_t out_size, size_t) {
    uint8_t data[KE_SYSINFO_BUFFER_SIZE];
    size_t size;
    int res = KeGetSystemInformation(type, data, out_size, &size);
    if (res != 0) {
        return res;
    }

    struct transfer tr = KeCreateTransferWritingToUser((void*) out_ptr, out_size, 0);
    return KePerformTransfer(&data, &tr, size);   /* copies no more than fits */
}

export pageableuserexec bool QuerySystemInformation(int type, void* buffer, size_t size) {
    size_t res = SystemCall4(SYS_QuerySystemInformation, (size_t) type, (size_t) buffer, size);
    if (res != 0) {
        SetLastError((int) res);
        return false;
    }
    return true;
}
