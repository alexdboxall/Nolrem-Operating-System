#pragma once

#include <stddef.h>


/*
 * The architecture interface.
 *
 * Every function named Arch...() is part of the generic interface between the
 * architecture-independent kernel and the architecture it is built for. Each
 * architecture must provide all of them, and they are all declared in this file
 * (so if you need a new one, add it here).
 *
 * Anything that is internal to an architecture is not called Arch...(), but is
 * instead named after that architecture (x86...() for x86), and is declared in
 * that architecture's own headers (e.g. arch/x86/include/x86.h) or kept static
 * in its source file. Code outside arch/ must not call those.
 */

/* ---- System calls ------------------------------------------------ */

/* THE FOLLOWING NEED TO BE DECLARED IN MACHINE/CONFIG.H, ideally STATIC INLINE */
#if 0
size_t SystemCall(int call, size_t arg1, size_t arg2, size_t arg3, size_t arg4);
size_t SystemCall1(size_t arg1);
size_t SystemCall2(size_t arg1, size_t arg2);
size_t SystemCall3(size_t arg1, size_t arg2, size_t arg3);
size_t SystemCall4(size_t arg1, size_t arg2, size_t arg3, size_t arg4);

int ArchRunWithIrqsOff(size_t(*func)(void));
int ArchRunWithIrqsOffWithContext(size_t(*func)(void*), void*);
#endif
#include <machine/config.h>

#include <common.h>


/* ---- Startup, CPU and idling ------------------------------------------------ */

void ArchUserIndicateSpinLoop(void);    /* must be exported */
void ArchIndicateSpinLoop(void);        /* must be exported */
void ArchIdle(void);

void ArchInit(void);    // very early on
void ArchInit2(void);   // after VFS, VMM, scheduler, etc. active
void ArchInit3(void);   // in its own thread, once clipdraw and winmgr loaded

// machine/config needs to do a typedef 'irqcontext_t' 

// machine needs to define these
//      #define ARCH_KRNL_VIRT_RANGE_BASE 
//      #define ARCH_KRNL_VIRT_RANGE_BYTES
//      #define ARCH_USER_AREA_BASE
//      #define ARCH_USER_AREA_LIMIT
//      #define ARCH_USER_APP_BASE
//      #define ARCH_USER_APP_LIMIT
//      #define ARCH_USER_KALIAS_BASE
//      #define ARCH_USER_KALIAS_LIMIT
//      #define ARCH_KRNL_MAPPING_BASE
//      #define ARCH_KRNL_BOOT_MAPPED_BYTES
//      #define ARCH_KRNL_FRAME_TABLE_LIMIT
//      #define ARCH_KRNL_PHYSICAL_BASE
//      #define ARCH_MAX_CPUS
//      #define ARCH_WORST_CASE_MAX_PAGES_TO_PROGRESS_INSTR
//      #define ARCH_NRML_CASE_MAX_PAGES_TO_PROGRESS_INSTR
//      typedef ... platform_cpu_data_t 
/*
* Non-inclusive of ARCH_USER_AREA_LIMIT
*/

/* ---- Time ------------------------------------------------------------------- */

/*
 * We give `timezone_offset` in case the architecture/configuration wants to use
 * local time to store the RTC.
 * 
 * Microseconds since 1601.
 * 
 * local = UTC + timezone_offset
 * 
 * `ArchSetUtcTime` returns an errno.
 */
export uint64_t ArchGetUtcTime(int64_t timezone_offset);
export int ArchSetUtcTime(uint64_t time, int64_t timezone_offset);

/*
 * A fast counter, for timing short things. It only ever counts up, and it
 * ticks ArchGetPerformanceCounterFrequency() times a second.
 *
 * What it counts is up to the architecture: the x86 build uses the CPU's cycle
 * counter where there is one (so a tick is a cycle), and otherwise the best it
 * can do, which is the 8254 timer (about 0.84us per tick). So never assume a
 * tick length; always divide by the frequency.
 *
 * It is not comparable between CPUs, as they do not necessarily agree on the
 * count, and it is not a clock: it starts at an arbitrary value. Use
 * KeGetTimeSinceBoot() for time.
 */
export uint64_t ArchGetPerformanceCounter(void);

/* Ticks of ArchGetPerformanceCounter() per second. */
export uint64_t ArchGetPerformanceCounterFrequency(void);

/*
 * The speed of the CPU, in kilohertz, measured at boot. Accurate to well under
 * a percent when the CPU has a cycle counter. Without one (i486) it is a rough
 * estimate that assumes a typical CPU, and it is rounded to whole megahertz.
 */
export uint32_t ArchGetCpuSpeed(void);

void ArchCallGlobalConstructors();


/* ---- Virtual memory --------------------------------------------------------- */

struct virt_page;
struct vas;

void ArchInitVas(struct vas* vas, bool first);
void ArchSyncVirt(struct vas* vas, struct virt_page* vp);
void ArchSwitchToVas(struct vas* vas);
bool ArchTryHandleSpecialPageFault(size_t virt);

/* must also clear them */
void ArchReadVirtDirtyAndAccessed(struct virt_page* vp);

/*
 * Code that is about to run after being read from a file (a page of the kernel being brought back in, a page of a
 * module) is first put through one of these, because the architecture may have changed what is in memory after it
 * was loaded, which would otherwise be undone whenever a page is thrown away and read in again.
 *
 * `code` has `bytes` of what the file has for the code that will be at `virt`. The first is for the kernel's own 
 * code. The second is for the code that has 'indirect' (see common.h) functions at the addresses in `entries`:
 * each is the address of one of them, as the code is linked, and so in the same terms as `virt`. Neither needs
 * the page to be the whole of anything: the changes are made as far as they are on the part that was given.
 *
 * They must not be pageable, as they run as pages are read in.
 */
void ArchPatchKernelCode(uint8_t* code, size_t virt, size_t bytes);
void ArchPatchIndirectEntries(uint8_t* code, size_t virt, size_t bytes, const size_t* entries, size_t count);

/*
 * Whether those do anything, which is only so on a CPU that has something to be patched in (indirect branch tracking on
 * x86). On any other they do nothing, and so the code that is read in is what the file has. Decided before anything is
 * loaded, so there is no need to read the tables or make the loaders for the pages if it is false.
 */
bool ArchPatchesIndirectEntries(void);

size_t ArchLockToCpu(void);
void ArchUnlockFromCpu(size_t rv);
void ArchMapKernelPageDirectly(size_t phys, size_t virt);

/*
 * The other half of ArchMapKernelPageDirectly(): takes the page away again, and returns the frame that was
 * mapped there (the caller owns it, and so frees it), or 0 if nothing was mapped. It never allocates, so it
 * is no problem where there is no memory.
 */
size_t ArchUnmapKernelPageDirectly(size_t virt);
size_t ArchGetTemporaryPage(size_t phys);
void ArchReleaseTemporaryPage(size_t virt);

/* ---- CPUs and interrupts ---------------------------------------------------- */

int ArchGetCpuNum(void);

bool ArchAreInterruptsEnabled(void);
void ArchEnableInterrupts(void);
void ArchDisableInterrupts(void);

struct cpu_data;

void ArchInitPlatformSpecificData(struct cpu_data* cpu);

/* ---- Threads ---------------------------------------------------------------- */

struct thread;
void ArchSwitchThread(struct thread* old_thr, struct thread* new_thr);
void ArchSetupNewThreadEntry(struct thread* thr, void(*entry)(void*), void*);

/*
 * Calls `entry(ctxt)` in user mode, on the user stack `user_stack`, and returns
 * once it has returned. Returns 0 on success (the function's return value is
 * then in `curr_thr->low_side_result`), or an errno if it could not be called.
 * The two cannot be confused: the user function's return value never goes
 * through the return value of this.
 */
int ArchCallOnLowSide(int(*entry)(void*), size_t user_stack, void* ctxt, struct thread* curr_thr);

/*
 * The other half of ArchCallOnLowSide. Called (from the `int 0x61` handler) with
 * `curr_thr->low_side_result` already set. It does not return to its caller, but
 * instead makes the matching ArchCallOnLowSide return 0.
 */
void ArchResumeHighSide(struct thread* curr_thr);

/*
 * Sets the stack that the CPU switches to on the next user -> kernel transition
 * (an interrupt, system call or fault from user mode) on this CPU.
 * It is set to `kernel_stack_top` whenever a thread is switched to, so this only 
 * needs to be called when `kernel_stack_top` changes under the running thread.
 */
void ArchSetKernelEntryStack(size_t kernel_esp);

size_t ArchGetBootThreadStackBase(void);
size_t ArchGetBootThreadStackSize(void);

/* ---- Floating point and SIMD ------------------------------------------------ */

/*
 * The registers of the FPU, and of whatever else is there for numbers (MMX, SSE, AVX...) are one block of state
 * to the rest of the kernel. A thread only has a copy of its own if it has used any of them, and it is
 * switched lazily: see task/fpu.c, which is the user of all of this.
 *
 * The CPU can be told to fault (a "device not available" exception) on the first use of any of it, which is how
 * the kernel knows that a thread is using it.
 */

/* Whether there is anything to switch. If not, there are no state areas, and no fault is ever handled. */
bool ArchFpuSupported(void);

/*
 * How many bytes to allocate for one thread's state. The block can be anywhere: the arch functions below
 * deal with any alignment that it needs. Don't use more than one at once on a given block.
 */
size_t ArchFpuStateSize(void);

/* Fills a block with the state that a thread starts with: what the registers are after a reset. */
void ArchFpuInitState(void* state);

/* Copies the registers to / from a block. The trap must be off (the registers are in use) for both. */
void ArchFpuSave(void* state);
void ArchFpuLoad(void* state);

/*
 * With 'trap' set, the next use of the registers on this CPU causes the fault, and with it clear they can be used
 * freely. Use happening while the trap is on, and the kernel (not the thread's registers) being what is in them,
 * is what keeps one thread's numbers from another.
 */
void ArchFpuTrapOnUse(bool trap);

/* ---- Debugging -------------------------------------------------------------- */

/* If true, the hardware timer will not call KeAdvanceTimer */
void ArchDebugInhibitTimerAdvance(bool inhibit);

/* ---- Modules ---------------------------------------------------------------- */

struct module;
struct module_sym_entry;
struct file;
struct cpz_image;

/*
 * Reads the symbols that the module in `file` exports. They are given as they are linked (the instance adds its 
 * address), as a newly allocated array of `*out_count` entries (NULL if there are none), each holding a 
 * reference to its name's atom. The array is not sorted. `use_hash` says whether the atoms only get the hash of the
 * name, rather than the name too.
 * 
 * If `cpz` is not NULL, the file is a CPZ image (cpz.h) that `file` is the compressed form of, and it is the
 * DECOMPRESSED contents that are read. Otherwise the module is `file` as it is.
 *
 * Returns 0, ENOEXEC if the file isn't a usable module, or ENOMEM.
 */
int ArchLoadSymbols(struct file* file, struct cpz_image* cpz, bool use_hash, struct module_sym_entry** out_symbols, int* out_count);

/*
 * Reads everything else about a module that a file has: what is to be loaded of it (`segments`, `image_size`), 
 * what has to be relocated (`relocs`, `fixups` and `page_relocs`, which are made with the module_reloc_builder of
 * module.h: see KeRelocBuilderAdd()), what it needs (`dependencies`) and 
 * what it calls itself, if it says (`module_name`, which is left NULL otherwise). `mod` has to be empty. 
 * Everything is filled in or, on failure, left empty. The names are given as they are in the file.
 *
 * `cpz` is as for ArchLoadSymbols(). The offsets in `segments` are in the decompressed image then.
 *
 * Returns 0, ENOEXEC if the file isn't a usable module (or has relocations that can't be done), or ENOMEM.
 */
int ArchLoadModuleInfo(struct file* file, struct cpz_image* cpz, struct module* mod);

/*
 * Where `bytes` bytes of the running kernel, at `virt`, are in the kernel's executable file (`out_offset`).
 * The range has to be all in the file in one piece, so that what is in the file is what is in memory.
 * Returns 0, ENOEXEC (the file isn't the kernel's, or part of the range isn't in it), or ENOMEM.
 */
int ArchLocateInExecutable(struct file* file, size_t virt, size_t bytes, size_t* out_offset);

/*
 * Works out what is to be put in place for a relocation: `result` from `old`, what is already there. S is the
 * symbol's address and `base` where the module is. `offset` is where it is from `base`. 
 * Returns false for a `mode` that this doesn't know (ArchLoadModuleInfo() doesn't produce those).
 */
bool ArchComputeRelocation(uint8_t mode, size_t S, size_t base, size_t offset, size_t old, size_t* result);

/* How many bytes (at most sizeof(size_t)) of the image a relocation of that mode changes. */
size_t ArchGetRelocationSize(uint8_t mode);


void ArchFlushBranchPredictor(void);
void ArchPermitKernelAccessUsermode(void);
void ArchRevokeKernelAccessUsermode(void);

/* I.e. true if there's a real perf counter, false if it's emulated */
bool ArchIsPerformanceCounterFastToRead(void);

/* Returns number of bits of randomness if success. Or 0 if fail. 
 * The random bits ought be the lower bits. */
int ArchTryGetHardwareRNG(uint64_t* out_if_success);


/* 
 * Returns true if this page should be marked as reserved during the first stage
 * of phys init, e.g. things like the bootloader tables should be marked as 
 * reserved.
 * 
 * At KeReinitPhys, these pages are available again.
 */
bool ArchIsPhysicalPageReservedInBootStage1(size_t addr);

/* The same as above, but lets you enumerate them. Returns 0 past the bounds.*/
size_t ArchEnumerateBootStage1ReservedPhys(int index);


