#include <common.h>
#include <spinlock.h>
#include <heap.h>
#include <vmm.h>
#include <log.h>
#include <machine/x86.h>
#include <phys.h>
#include <string.h>
#include <arch.h>
#include <panic.h>

/*
 * There are two kinds of paging, chosen once at boot (asm/entry.s) and then fixed:
 *
 *      Classic:    Two levels (a directory of 1024 entries, then tables of 1024 entries), 32 bit entries.
 *                  This is what the i486 has, and is used on anything that does not have both PAE and NX.
 *
 *      PAE:        Three levels (a pointer table of 4 entries, then directories of 512 entries, then tables of 512
 *                  entries), with 64 bit entries. All we want from it is the no-execute bit (bit 63), but there's
 *                  no choice but to change the whole format to get it. Addresses (virtual and physical) are still
 *                  only 32 bits, so the top half of each entry is nothing but the NX bit.
 *
 * Both use a recursive mapping, so all the tables of the current address space can be reached at fixed addresses.
 * Classic does this with the last directory entry pointing back at the directory. PAE does it with the last 4 entries
 * of the last directory (the one for 0xC0000000 and up) pointing at the four directories, as that makes the tables
 * and directories each appear as one flat array:
 *
 *                      Classic                         PAE
 *      page tables     0xFFC00000 (4MB, 4 byte)        0xFF800000 (8MB, 8 byte), index is virt >> 12
 *      directory       0xFFFFF000 (4KB, 4 byte)        0xFFFFC000 (16KB, 8 byte), index is virt >> 21
 *
 * (And in PAE, that last directory can't be shared between address spaces like the kernel's tables would be
 * otherwise, as those four entries have to point at that address space's own directories. So each address space has
 * its own copy, and the kernel's page tables are copied into them lazily on a page fault, as is also done for the
 * classic kind.)
 */

#define KRNL_TABLE_SLOTS                512     /* max kernel page tables: 256 for classic, 508 for PAE */

#define RECURSIVE_BASE_TABLES           0xFFC00000
#define RECURSIVE_DIRECTORY             0xFFFFF000

#define PAE_RECURSIVE_BASE_TABLES       0xFF800000
#define PAE_RECURSIVE_DIRECTORIES       0xFFFFC000
#define PAE_RECURSIVE_FIRST_SLOT        508     /* the four entries of the last directory */

#define PAGE_PRESENT        (1ULL << 0) // Bit 0: Page is present in memory
#define PAGE_WRITE          (1ULL << 1) // Bit 1: Read/Write (1 = writable, 0 = read-only)
#define PAGE_USER           (1ULL << 2) // Bit 2: User/Supervisor (1 = user mode accessible)
#define PAGE_PWT            (1ULL << 3) // Bit 3: Page-level write-through caching
#define PAGE_PCD            (1ULL << 4) // Bit 4: Page-level cache disable
#define PAGE_ACCESSED       (1ULL << 5) // Bit 5: Set by CPU when read/written
#define PAGE_DIRTY          (1ULL << 6) // Bit 6: Set by CPU when written to
#define PAGE_ACCESSED_BIT   5
#define PAGE_DIRTY_BIT      6
#define PAGE_SIZE_HUGE      (1ULL << 7) // Bit 7: 2MB/1GB page (or PAT at 4KB PTE level)
#define PAGE_GLOBAL         (1ULL << 8) // Bit 8: Global translation (don't flush on CR3 switch)
#define PAGE_NX             (1ULL << 63)// Bit 63: Not executable (PAE only)


// The address of these symbols is the important thing, not the symbol
// value itself.
extern uint32_t boot_page_directory[];     /* one page */
extern char boot_page_table1[];            /* one page */
extern char boot_pae_pdpt[];    /* one page */
extern char boot_pae_pd[];      /* four pages: the directories for 0GB, 1GB, 2GB and 3GB+ */
extern char boot_pae_pt[];      /* two pages: they map the first 4MB of memory */

/* Set by asm/entry.s. If it's set, NX is on too. */
extern uint32_t x86_pae_enabled;

static size_t kernel_page_tables_phys[KRNL_TABLE_SLOTS] = {0};

static size_t scratch_virt_region;

static struct vas* kernel_vas;

bool x86PaeEnabled(void) {
    return x86_pae_enabled != 0;
}

static void x86Invalidate(size_t virt) {
    asm volatile("invlpg (%0)" : : "r"(virt) : "memory");
}

/*
 * Everything below treats a table as an address and an index, with entries being 4 or 8 bytes, to avoid
 * the rest having to care which kind of paging it is.
 */

/* A table covers 4MB (classic) or 2MB (PAE) of address space. */
static size_t x86TableShift(void) {
    return x86_pae_enabled ? 21 : 22;
}

static size_t x86EntriesPerTable(void) {
    return x86_pae_enabled ? 512 : 1024;
}

static volatile uint32_t* x86EntryAddress(size_t table, size_t index) {
    return (volatile uint32_t*) (table + index * (x86_pae_enabled ? 8 : 4));
}

static uint64_t x86ReadEntry(size_t table, size_t index) {
    volatile uint32_t* entry = x86EntryAddress(table, index);
    uint64_t value = entry[0];
    if (x86_pae_enabled) {
        value |= ((uint64_t) entry[1]) << 32;
    }
    return value;
}

/*
 * A 64 bit entry is written as two 32 bit stores (this has to run on a CPU without cmpxchg8b, and without
 * knowing if it can use the other ways to do it), which means that another CPU, or the walk the CPU does itself
 * on an interrupt, could see half of it. Doing it in this order means the worst it can see is a present entry
 * with the wrong NX bit, which either faults when it shouldn't (which the page fault handler treats as the
 * harmless stale-entry case, as it re-checks the page) or lets an execute through for a moment. The physical
 * address is in the low half, so it's never wrong.
 */
static void x86WriteEntry(size_t table, size_t index, uint64_t value) {
    volatile uint32_t* entry = x86EntryAddress(table, index);
    if (!x86_pae_enabled) {
        entry[0] = (uint32_t) value;
    } else if (value & PAGE_PRESENT) {
        entry[1] = (uint32_t) (value >> 32);
        entry[0] = (uint32_t) value;
    } else {
        entry[0] = (uint32_t) value;
        entry[1] = (uint32_t) (value >> 32);
    }
}

/*
 * Clears one of the bits in the low 32 bits of an entry, and says whether it was set. The CPU can set accessed and
 * dirty at any time, so the reading and the clearing have to be one atomic step: if it was a read and then a clear,
 * a bit that the CPU set in between would be cleared without ever having been seen.
 */
static bool x86TestAndClearEntryBit(size_t table, size_t index, unsigned bit) {
    volatile uint32_t* entry = x86EntryAddress(table, index);
    bool was_set;
    asm volatile("lock btrl %2, %0" : "+m"(*entry), "=@ccc"(was_set) : "Ir"(bit) : "memory");
    return was_set;
}

static size_t x86DirectoryArray(void) {
    return x86_pae_enabled ? PAE_RECURSIVE_DIRECTORIES : RECURSIVE_DIRECTORY;
}

static uint64_t x86ReadPde(size_t virt) {
    return x86ReadEntry(x86DirectoryArray(), virt >> x86TableShift());
}

static void x86WritePde(size_t virt, uint64_t value) {
    x86WriteEntry(x86DirectoryArray(), virt >> x86TableShift(), value);
}

/* The address at which the page table that covers 'virt' can be accessed. It may not exist. */
static size_t x86PageTableOf(size_t virt) {
    return (x86_pae_enabled ? PAE_RECURSIVE_BASE_TABLES : RECURSIVE_BASE_TABLES)
            + (virt >> x86TableShift()) * PAGE_SIZE;
}

static size_t x86PteIndex(size_t virt) {
    return (virt / PAGE_SIZE) & (x86EntriesPerTable() - 1);
}

static uint64_t x86ReadPte(size_t virt) {
    if (!(x86ReadPde(virt) & PAGE_PRESENT)) {
        return 0;
    }
    return x86ReadEntry(x86PageTableOf(virt), x86PteIndex(virt));
}

static bool x86InKernelRange(size_t virt) {
    return virt >= ARCH_KRNL_MAPPING_BASE;
}

/*
 * Which of the kernel's page tables a virtual address is in, or -1 if it isn't in one (the top of the address space
 * is the recursive mapping, and that's different for every address space).
 */
static int x86KernelTableSlot(size_t virt) {
    if (!x86InKernelRange(virt)) {
        return -1;
    }
    size_t slot = (virt >> x86TableShift()) - (ARCH_KRNL_MAPPING_BASE >> x86TableShift());
    size_t slots = (((size_t) 0 - ARCH_KRNL_MAPPING_BASE) >> x86TableShift()) - (x86_pae_enabled ? 4 : 1);

    return slot < slots ? (int) slot : -1;
}

/*
 * If it handled the page fault, returns true. If it has not handled it, and
 * needs the normal handler to run, returns false.
 */
bool ArchTryHandleSpecialPageFault(size_t virt) {
    /*
     * Check if this page fault was due to a new kernel page table being added,
     * but has not yet been lazy loaded into this VAS.
     */
    int slot = x86KernelTableSlot(virt);
    if (slot < 0) {
        return false;
    }
    if (!(x86ReadPde(virt) & PAGE_PRESENT) && kernel_page_tables_phys[slot] != 0) {
        x86WritePde(virt, kernel_page_tables_phys[slot] | PAGE_PRESENT | PAGE_WRITE);
        x86Invalidate(x86PageTableOf(virt));
        return true;
    }
    return false;
}


pageable void ArchSwitchToVas(struct vas* vas) {
    asm volatile ("mov %0, %%cr3" : : "r" (vas->arch_data));
}

static uint64_t x86TranslateToEntry(struct virt_page* vp) {
    uint64_t phys = vp->phys & ~0xFFF;
    uint64_t flags = 0;

    flags |= (vp->present && !vp->busy) ? PAGE_PRESENT : 0;
    /*
     * A page that tracks whether it has been written (see 'track_dirty') is read only until it has been: the first
     * write faults, and the fault handler sets 'dirty' and comes back through here. The CPU's dirty bit isn't used, as
     * it can be set at any time by any CPU, and it can't be read and cleared as one step with what it is a copy of.
     */
    flags |= (vp->write && (!vp->track_dirty || vp->dirty)) ? PAGE_WRITE : 0;
    flags |= vp->user ? PAGE_USER : 0;
    flags |= (x86_pae_enabled && !vp->executable) ? PAGE_NX : 0;

    /*
     * The global flag only exists on Pentium and later. But the i486 ignores
     * this bit, even though it's meant to be reserved as zero. So it's fine to
     * set.
     */
    flags |= x86InKernelRange(vp->virt) ? PAGE_GLOBAL : 0;

    return phys | flags;
}

/* An entry for a page the kernel uses for itself, and so is never to be executed. */
static uint64_t x86KernelDataEntry(size_t phys) {
    return (phys & ~0xFFF) | PAGE_PRESENT | PAGE_WRITE | (x86_pae_enabled ? PAGE_NX : 0);
}

void ArchReadVirtDirtyAndAccessed(struct virt_page* vp) {
    if (!(x86ReadPde(vp->virt) & PAGE_PRESENT)) {
        /* Can't be dirty or accessed if it doesn't exist. */
        return;
    }

    size_t table = x86PageTableOf(vp->virt);
    size_t index = x86PteIndex(vp->virt);

    /*
     * Take them, and clear them, so the next time they mean 'since now'. (It used to clear the bits of the first entry
     * of the table, not of this entry.) The CPU will not set them again while it has a TLB entry that already says they
     * are set, hence the invalidate.
     *
     * 'dirty' is added to and never dropped. For a page that tracks it (see 'track_dirty') it is the kernel's own, set by
     * the write fault, and the CPU's bit can't say anything it doesn't know. For one that doesn't, this is only ever a
     * write that got past a read only mapping (the kernel's own code as it is patched), and that has to stay seen.
     */
    if (x86TestAndClearEntryBit(table, index, PAGE_DIRTY_BIT)) {
        vp->dirty = 1;
    }
    vp->accessed = x86TestAndClearEntryBit(table, index, PAGE_ACCESSED_BIT);
    x86Invalidate(vp->virt);
}

static void x86SetPte(struct vas* vas, size_t virt, uint64_t entry) {
    /*
     * This only ever operates through the recursive mapping, so it can only
     * touch the VAS that is currently loaded.
     */
    if (vas != KeGetCurrentVas()) {
        KeLogPrintf("x86SetPte called in non-current VAS!");
        KePanic(PANIC_INVALID_ARCH_OPERATION);
    }

    if (!(x86ReadPde(virt) & PAGE_PRESENT)) {
        /* Time to map a new table. */
        size_t phys = KeAllocPhysBypass();      /* a page table is wanted by the fault that maps the page: see phys.h */
        if (phys == 0) {
            /* Mapping frame 0 as the page table would corrupt whatever lives there. */
            KePanic(PANIC_OUT_OF_MEMORY);
        }
        x86WritePde(virt, phys | PAGE_PRESENT | PAGE_WRITE);
        size_t table = x86PageTableOf(virt);
        x86Invalidate(table);
        memset((void*) table, 0, PAGE_SIZE);

        if (x86InKernelRange(virt)) {
            int slot = x86KernelTableSlot(virt);
            if (slot < 0) {
                KePanic(PANIC_INVALID_ARCH_OPERATION);
            }
            kernel_page_tables_phys[slot] = phys;
        }
    }

    x86WriteEntry(x86PageTableOf(virt), x86PteIndex(virt), entry);
    x86Invalidate(virt);   /* always the current VAS, see above */
}

void ArchSyncVirt(struct vas* vas, struct virt_page* vp) {
    x86SetPte(vas, vp->virt, x86TranslateToEntry(vp));
}

size_t ArchGetTemporaryPage(size_t phys) {
    size_t cpu_num = ArchGetCpuNum();
    x86SetPte(KeGetCurrentVas(), scratch_virt_region + cpu_num * PAGE_SIZE, x86KernelDataEntry(phys));
    return scratch_virt_region + cpu_num * PAGE_SIZE;
}

size_t ArchUnmapKernelPageDirectly(size_t virt) {
    /* Look first: x86SetPte() would build a whole page table to write a zero into, if there wasn't one. */
    uint64_t entry = x86ReadPte(virt);
    if (!(entry & PAGE_PRESENT)) {
        return 0;
    }
    x86SetPte(KeGetCurrentVas(), virt, 0);
    return ((size_t) entry) & ~(size_t) 0xFFF;
}

void ArchReleaseTemporaryPage(size_t virt) {
    ArchUnmapKernelPageDirectly(virt);
}

void ArchMapKernelPageDirectly(size_t phys, size_t virt) {
    x86SetPte(KeGetCurrentVas(), virt, x86KernelDataEntry(phys));
}

pageable void ArchInitVas(struct vas* vas, bool first) {
    if (first) {
        kernel_vas = vas;

        if (x86_pae_enabled) {
            size_t pt_phys = ((size_t) boot_pae_pt) - ARCH_KRNL_MAPPING_BASE;
            kernel_page_tables_phys[0] = pt_phys;
            kernel_page_tables_phys[1] = pt_phys + PAGE_SIZE;
            vas->arch_data = SubVoidPtr((void*) boot_pae_pdpt, ARCH_KRNL_MAPPING_BASE);

            /*
             * Set up recursive mapping: the last four entries of the last directory are the four directories.
             * (The first of the four are the ones for the lower 3GB, which a new address space will have its own of.)
             */
            for (size_t i = 0; i < 4; ++i) {
                size_t directory_phys = (((size_t) boot_pae_pd) - ARCH_KRNL_MAPPING_BASE) + i * PAGE_SIZE;
                x86WriteEntry(((size_t) boot_pae_pd) + 3 * PAGE_SIZE, PAE_RECURSIVE_FIRST_SLOT + i,
                              directory_phys | PAGE_PRESENT | PAGE_WRITE);
            }
        } else {
            kernel_page_tables_phys[0] = ((size_t) boot_page_table1) - ARCH_KRNL_MAPPING_BASE;
            vas->arch_data = SubVoidPtr((void*) boot_page_directory, ARCH_KRNL_MAPPING_BASE);

            /* Set up recursive mapping. */
            boot_page_directory[1023] = ((size_t) vas->arch_data) | PAGE_PRESENT | PAGE_WRITE;
        }

        /*
         * For the user-accessible pages of the kernel, we just map them into
         * the user VAS independently (pointing to the same physical memory, but
         * in the user VAS). That means these mappings can stay ring-0, and
         * allows SMEP to work.
         */

        scratch_virt_region = KeAllocVirt(PAGE_SIZE * ARCH_MAX_CPUS);
        for (size_t i = 0; i < (size_t) ARCH_MAX_CPUS; ++i) {
            x86SetPte(vas, scratch_virt_region + i * PAGE_SIZE, 0);
        }

    } else {
        /*
         * Nothing makes any other address spaces yet. When something does, with classic paging it's a copy of the
         * kernel's half of the directory. With PAE it's a new pointer table (32 byte aligned, and under 4GB,
         * as arch_data is its physical address) and three new directories for the lower 3GB, and a copy of the
         * kernel's last directory with its last four entries changed to point to the new ones. The kernel's page
         * tables get filled in on demand (see ArchTryHandleSpecialPageFault), as usual.
         */
    }

    /* Make the recursive mapping go live. */
    if (first) {
        ArchSwitchToVas(vas);
    }
}
