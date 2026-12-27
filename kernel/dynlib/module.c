#include <obj.h>
#include <thread.h>
#include <heap.h>
#include <module.h>
#include <common.h>
#include <string.h>
#include <arch.h>
#include <vfs.h>
#include <fcntl.h>
#include <spinlock.h>
#include <panic.h>
#include <log.h>
#include <unaligned.h>
#include <vmm.h>
#include <allocvirt.h>
#include <errno.h>
#include <aio.h>
#include <transfer.h>
#include <assert.h>
#include <cpz.h>
#include <scheduler.h>      // KePostMessageIrq
#include <prof.h>

/*
 * See module.h for what a module and an instance are.
 *
 * Locking: `modlock` protects the list of modules, and, for each module, its list of instances and, for each
 * instance, its `listed` flag and `uses`. Nothing is allocated or freed with it held (and nothing blocks), so
 * everything is allocated first and thrown away if it turned out not to be needed.
 *
 * A module is never changed once it has been put on the list, so it can be read without a lock. The same goes
 * for an instance, apart from the fields above.
 */

#define MODULE_MAX_DEPENDENCY_DEPTH     16

#ifndef no_inline
#define no_inline __attribute__((noinline))
#endif

/*
 * What is 'pageable' here is the loading and unloading of modules: it runs in an ordinary thread, with no lock held,
 * and is wanted once per module. What is not, is either on the path of a page fault (KeRelocatableReload() and what
 * it uses: a fault can't wait for code that is itself not there), is called from a cleanup function (which can be
 * called from anywhere), or holds `modlock`. That is a spinlock, so nothing that runs while it is held can fault.
 * Those are kept as functions of their own (no_inline) so that they stay out of the pageable ones that call them.
 *
 * The exception is the part of a load that reads the module's file (KeOpenModule() down to KeCreateModuleFromFile(), the
 * relocation builder and the sorting of the symbols). It reads the file as memory, which is demand paged, so each of
 * its reads can fault, and that can't fail. If its code were pageable too, a fault on either would be able to take
 * the frame of the other when memory is short. Locked, all that the load needs is one frame for the page that it is
 * reading (and a thread's pins, see KeHandlePageFault(), are for what a single instruction of it needs).
 */

static struct module* module_list_head;
static struct spinlock modlock;

/* Where the aliases of the kernel's 'userexec' pages are in every user address space (see 'Usermode' in module.h). */
static struct virt_arena user_alias_arena;

/* The pages of the image that a segment is in: from this one (an offset from the start of the module), for this many. */
static size_t KeSegmentFirstPage(const struct module_segment* seg) {
    return seg->vaddr & ~((size_t) PAGE_SIZE - 1);
}

static size_t KeSegmentPages(const struct module_segment* seg) {
    size_t end = (seg->vaddr + seg->mem_size + PAGE_SIZE - 1) & ~((size_t) PAGE_SIZE - 1);
    return (end - KeSegmentFirstPage(seg)) / PAGE_SIZE;
}

/* Where in the file the first of those pages is from. (The file has the same as the image, a whole page back from where the segment is.) */
static size_t KeSegmentFileOffsetOfFirstPage(const struct module_segment* seg) {
    return seg->file_offset - (seg->vaddr - KeSegmentFirstPage(seg));
}

indirect static void KeCleanupModule(void* _mod) {
    struct module* mod = _mod;
    for (int i = 0; i < mod->num_symbols; ++i) {
        KeDerefModuleSymbolNameAtom(mod->symbols[i].sym_name);
    }
    for (int i = 0; i < mod->num_fixups; ++i) {
        if (mod->fixups[i].flags & MODRELOC_IMPORT) {
            KeDerefModuleSymbolNameAtom((modsymatom_t) mod->fixups[i].value);
        }
    }
    for (int i = 0; i < mod->num_dependencies; ++i) {
        FreeHeap(mod->dependencies[i].name);
    }
    if (mod->symbols != NULL)       FreeHeap(mod->symbols);
    if (mod->indirect_entries != NULL) FreeHeap(mod->indirect_entries);
    if (mod->relocs != NULL)        FreeHeap(mod->relocs);
    if (mod->page_relocs != NULL)   FreeHeap(mod->page_relocs);
    if (mod->fixups != NULL)        FreeHeap(mod->fixups);
    if (mod->segments != NULL)      FreeHeap(mod->segments);
    if (mod->dependencies != NULL)  FreeHeap(mod->dependencies);
    if (mod->cpz != NULL)           KeDerefObject(mod->cpz);        /* (it has its own reference on the file) */
    if (mod->file != NULL)          KeDerefObject(mod->file);
    if (mod->path != NULL)          FreeHeap(mod->path);
    if (mod->module_name != NULL)   FreeHeap(mod->module_name);
    FreeHeap(mod);
}

/*
 * Only runs when nothing refers to the instance any more, which includes the list of instances, so
 * it isn't on the list. (The address space it was using is given back by KeCloseModule(), not here.)
 */
indirect static void KeCleanupModuleInstance(void* _inst) {
    struct module_instance* inst = _inst;
    struct module_instance_use* use = inst->uses;
    while (use != NULL) {
        /* Someone let go without KeCloseModule(). We can't tell that the address space is still there to give
         * the range back to, so it is left taken. */
        struct module_instance_use* next = use->next;
        FreeHeap(use);
        use = next;
    }
    if (inst->open_deps != NULL) {
        /* Entries are NULL for ones that weren't opened (if creating the instance failed part of the way). */
        for (int i = 0; i < inst->mod->num_dependencies; ++i) {
            if (inst->open_deps[i] != NULL) {
                KeDerefObject(inst->open_deps[i]);
            }
        }
        FreeHeap(inst->open_deps);
    }
    if (inst->seg_origins != NULL) {
        for (int i = 0; i < inst->mod->num_segments; ++i) {
            KeFreeFileOrigins(inst->seg_origins[i], KeSegmentPages(&inst->mod->segments[i]));
        }
        FreeHeap(inst->seg_origins);
    }
    if (inst->fixup_values != NULL) {
        FreeHeap(inst->fixup_values);
    }
    for (int i = 0; i < inst->num_aliases; ++i) {
        if (inst->aliases[i].owns_origins) {
            KeFreeFileOrigins(inst->aliases[i].origins, inst->aliases[i].pages);
        }
    }
    if (inst->alias_bytes != 0) {
        KeFreeVirtEx(&user_alias_arena, inst->alias_base, inst->alias_bytes);
    }
    KeDerefObject(inst->mod);
    FreeHeap(inst);
}

pageable void KeInitModule(void) {
    KeRegisterObjectType(OBJ_MODULE, KeCleanupModule);
    KeRegisterObjectType(OBJ_MODULE_INSTANCE, KeCleanupModuleInstance);
    KeInitSpinlock(&modlock);
    KeInitModuleSymbolAtoms();
    if (KeInitVirtArena(&user_alias_arena, ARCH_USER_KALIAS_BASE, ARCH_USER_KALIAS_LIMIT - ARCH_USER_KALIAS_BASE) != 0) {
        KePanic(PANIC_OUT_OF_MEMORY);       /* boot time: a user address space can't be used without it */
    }
}

/* ---- Symbols ----------------------------------------------------------------- */

/* Sorts by atom (a shell sort: no recursion, no allocation, and the tables can be a few thousand long). */
static void KeSortModuleSymbols(struct module_sym_entry* syms, int count) {
    for (int gap = count / 2; gap > 0; gap /= 2) {
        for (int i = gap; i < count; ++i) {
            struct module_sym_entry tmp = syms[i];
            int j = i;
            while (j >= gap && syms[j - gap].sym_name > tmp.sym_name) {
                syms[j] = syms[j - gap];
                j -= gap;
            }
            syms[j] = tmp;
        }
    }
}

static struct module_sym_entry* KeFindModuleSymbol(struct module* mod, modsymatom_t atom) {
    int lo = 0;
    int hi = mod->num_symbols;      /* [lo, hi) */
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        modsymatom_t found = mod->symbols[mid].sym_name;
        if (found == atom) {
            return &mod->symbols[mid];
        } else if (found < atom) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

/* ---- What usermode sees of the kernel and the drivers ------------------------------------------- */

/*
 * The address that usermode has for `addr`, which is in `dep` (an instance in the kernel's address space), or 0 if it has
 * none, which is when `addr` isn't in what is 'userexec': what is exported is not for usermode to call unless it is.
 */
static size_t KeUserAddressOf(const struct module_instance* dep, size_t addr) {
    if (!__atomic_load_n(&dep->aliases_ready, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    for (int i = 0; i < dep->num_aliases; ++i) {
        const struct module_alias* a = &dep->aliases[i];
        if (addr >= a->kernel_addr && addr - a->kernel_addr < a->pages * PAGE_SIZE) {
            return a->user_addr + (addr - a->kernel_addr);
        }
    }
    return 0;
}

/*
 * Works out (once) what an instance in the kernel's address space has that usermode may run, and where it will be seen in
 * the user address spaces: the same place in every one, taken from `user_alias_arena`. For the kernel that is what is in
 * .kuser and .pageablekuser; for a driver it is the segments that its linker script marks (PF_USEREXEC), which are
 * mapped from the same origins as the kernel's own mapping of them (so they are the same frames).
 */
static pageable int KeEnsureAliases(struct module_instance* inst) {
    if (__atomic_load_n(&inst->aliases_ready, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    struct module* mod = inst->mod;
    struct module_alias found[MODULE_MAX_ALIASES];
    int n = 0;
    int res = 0;
    memset(found, 0, sizeof(found));

    if (mod->builtin) {
        extern char __start_kuser[], __end_kuser[], __start_pageablekuser[], __end_pageablekuser[];
        size_t ranges[2][2] = {
            { (size_t) __start_kuser, (size_t) __end_kuser },
            { (size_t) __start_pageablekuser, (size_t) __end_pageablekuser },
        };
        for (int i = 0; i < 2 && res == 0; ++i) {
            size_t first = ranges[i][0] & ~((size_t) PAGE_SIZE - 1);
            size_t end = (ranges[i][1] + PAGE_SIZE - 1) & ~((size_t) PAGE_SIZE - 1);
            if (end <= first) {
                continue;
            }
            found[n].kernel_addr = first;
            found[n].pages = (end - first) / PAGE_SIZE;
            found[n].origins = KeCreateKernelAliasOrigins(first, found[n].pages);
            found[n].owns_origins = true;
            if (found[n].origins == NULL) {
                res = ENOMEM;
            } else {
                ++n;
            }
        }
    } else {
        for (int i = 0; i < mod->num_segments && res == 0; ++i) {
            const struct module_segment* seg = &mod->segments[i];
            if (!(seg->flags & MODSEG_USEREXEC)) {
                continue;
            }
            if (n == MODULE_MAX_ALIASES || inst->seg_origins == NULL || inst->seg_origins[i] == NULL) {
                res = ENOEXEC;
                break;
            }
            found[n].kernel_addr = inst->reloc_base + KeSegmentFirstPage(seg);
            found[n].pages = KeSegmentPages(seg);
            found[n].origins = inst->seg_origins[i];
            ++n;
        }
    }

    size_t bytes = 0;
    size_t base = 0;
    if (res == 0 && n > 0) {
        for (int i = 0; i < n; ++i) {
            bytes += found[i].pages * PAGE_SIZE;
        }
        base = KeAllocVirtEx(&user_alias_arena, bytes);
        if (base == 0) {
            res = ENOMEM;
        }
    }
    if (res != 0) {
        for (int i = 0; i < n; ++i) {
            if (found[i].owns_origins) {
                KeFreeFileOrigins(found[i].origins, found[i].pages);
            }
        }
        return res;
    }
    size_t at = base;
    for (int i = 0; i < n; ++i) {
        found[i].user_addr = at;
        at += found[i].pages * PAGE_SIZE;
    }

    KeAcquireSpinlock(&modlock);
    bool mine = !inst->aliases_ready;
    if (mine) {
        memcpy(inst->aliases, found, sizeof(found));
        inst->num_aliases = n;
        inst->alias_base = base;
        inst->alias_bytes = bytes;
        __atomic_store_n(&inst->aliases_ready, true, __ATOMIC_RELEASE);
    }
    KeReleaseSpinlock(&modlock);

    if (!mine) {
        /* Someone else got there first, and theirs is what the address spaces use. */
        for (int i = 0; i < n; ++i) {
            if (found[i].owns_origins) {
                KeFreeFileOrigins(found[i].origins, found[i].pages);
            }
        }
        if (bytes != 0) {
            KeFreeVirtEx(&user_alias_arena, base, bytes);
        }
    }
    return 0;
}

/* Maps the aliases of `inst` in the user address space `vas`: read and run, and not to be written to. */
static pageable int KeMapAliases(struct vas* vas, struct module_instance* inst) {
    for (int i = 0; i < inst->num_aliases; ++i) {
        const struct module_alias* a = &inst->aliases[i];
        int res = KeMapOriginsAt(vas, a->user_addr, a->origins, a->pages, VP_USER | VP_EXEC);
        if (res != 0) {
            for (int j = 0; j < i; ++j) {
                KeUnmapMemoryAt(vas, inst->aliases[j].user_addr, inst->aliases[j].pages * PAGE_SIZE);
            }
            return res;
        }
    }
    return 0;
}

static pageable void KeUnmapAliases(struct vas* vas, struct module_instance* inst) {
    for (int i = 0; i < inst->num_aliases; ++i) {
        KeUnmapMemoryAt(vas, inst->aliases[i].user_addr, inst->aliases[i].pages * PAGE_SIZE);
    }
}

/*
 * What a symbol of `dep` is to `user`: what its address is in the address space of `user`. For the usermode, an instance
 * of the kernel's is what the aliases show, and only the symbols in them; for anything else it is where it is.
 * (That is the address of `sym`, which is dep->mod's own entry for it.)
 */
static size_t KeSymbolAddressFor(const struct module_instance* user, const struct module_instance* dep, const struct module_sym_entry* sym) {
    size_t addr = sym->address + dep->reloc_base;
    if (user->user && !dep->user) {
        return KeUserAddressOf(dep, addr);
    }
    return addr;
}

export size_t KeResolveSymbolAtom(struct module_instance* user_of_symbol, modsymatom_t sym_name) {
    if (user_of_symbol == NULL || sym_name == MODSYMATOM_NONE) {
        return 0;
    }

    /* Its own first, then the ones that it depends on, in the order that it asked for them. */
    struct module_sym_entry* own = KeFindModuleSymbol(user_of_symbol->mod, sym_name);
    if (own != NULL) {
        return own->address + user_of_symbol->reloc_base;
    }
    for (int i = 0; i < user_of_symbol->mod->num_dependencies; ++i) {
        struct module_instance* dep = user_of_symbol->open_deps[i];
        struct module_sym_entry* found = KeFindModuleSymbol(dep->mod, sym_name);
        if (found != NULL) {
            size_t addr = KeSymbolAddressFor(user_of_symbol, dep, found);
            if (addr != 0) {
                return addr;
            }
        }
    }
    return 0;
}

export size_t KeResolveSymbol(struct module_instance* user_of_symbol, const char* sym_name) {
    return KeResolveSymbolAtom(user_of_symbol, KeFindModuleSymbolNameAtom(sym_name));
}

/* ---- Making a module's relocations ---------------------------------------------------- */

/* A relocation as it is added, before they are in order and in pages. */
struct module_reloc_raw {
    size_t offset;
    uint16_t fixup;
};

void KeRelocBuilderInit(struct module_reloc_builder* b, size_t image_size) {
    memset(b, 0, sizeof(*b));
    b->image_size = image_size;
}

int KeRelocBuilderReserve(struct module_reloc_builder* b, int count) {
    if (count <= 0) {
        return 0;
    }
    b->raw = AllocHeap((size_t) count * sizeof(struct module_reloc_raw));
    if (b->raw == NULL) {
        return ENOMEM;
    }
    b->capacity = count;
    return 0;
}

int KeRelocBuilderAdd(struct module_reloc_builder* b, size_t offset, uint8_t mode, uint8_t flags, size_t value) {
    int res = 0;
    int index = -1;
    if (b->count >= b->capacity || offset >= b->image_size) {
        res = ENOEXEC;
    }

    if (res == 0) {
        /* Most are the same as the one before, or one of the first few. */
        if (b->num_fixups > 0 && b->fixups[b->last_fixup].value == value && b->fixups[b->last_fixup].mode == mode
                && b->fixups[b->last_fixup].flags == flags) {
            index = b->last_fixup;
        }
        for (int i = 0; i < b->num_fixups && index < 0; ++i) {
            if (b->fixups[i].value == value && b->fixups[i].mode == mode && b->fixups[i].flags == flags) {
                index = i;
            }
        }
    }

    if (res == 0 && index < 0) {
        if (b->num_fixups >= MODULE_MAX_FIXUPS) {
            res = ENOEXEC;
        } else if (b->num_fixups == b->fixups_capacity) {
            int new_capacity = b->fixups_capacity == 0 ? 32 : b->fixups_capacity * 2;
            struct module_fixup* bigger = AllocHeap((size_t) new_capacity * sizeof(struct module_fixup));
            if (bigger == NULL) {
                res = ENOMEM;
            } else {
                if (b->fixups != NULL) {
                    memcpy(bigger, b->fixups, (size_t) b->num_fixups * sizeof(struct module_fixup));
                    FreeHeap(b->fixups);
                }
                b->fixups = bigger;
                b->fixups_capacity = new_capacity;
            }
        }
        if (res == 0) {
            index = b->num_fixups++;
            b->fixups[index] = (struct module_fixup) { .value = value, .mode = mode, .flags = flags };
            /* The fixup is the one that has the caller's reference on the atom now. */
            b->raw[b->count++] = (struct module_reloc_raw) { .offset = offset, .fixup = (uint16_t) index };
            b->last_fixup = index;
            return 0;
        }
    }

    if (res == 0) {
        /* One that is already there has its reference, so this one's is not needed. */
        b->raw[b->count++] = (struct module_reloc_raw) { .offset = offset, .fixup = (uint16_t) index };
        b->last_fixup = index;
    }
    if ((flags & MODRELOC_IMPORT) && (res != 0 || index >= 0)) {
        KeDerefModuleSymbolNameAtom((modsymatom_t) value);
    }
    return res;
}

void KeRelocBuilderAbort(struct module_reloc_builder* b) {
    for (int i = 0; i < b->num_fixups; ++i) {
        if (b->fixups[i].flags & MODRELOC_IMPORT) {
            KeDerefModuleSymbolNameAtom((modsymatom_t) b->fixups[i].value);
        }
    }
    if (b->raw != NULL)     FreeHeap(b->raw);
    if (b->fixups != NULL)  FreeHeap(b->fixups);
    memset(b, 0, sizeof(*b));
}

/* Sorts by where they are, which is what the pages need. (A shell sort: no recursion, no allocation.) */
static pageable void KeSortRawRelocations(struct module_reloc_raw* raw, int count) {
    for (int gap = count / 2; gap > 0; gap /= 2) {
        for (int i = gap; i < count; ++i) {
            struct module_reloc_raw tmp = raw[i];
            int j = i;
            while (j >= gap && raw[j - gap].offset > tmp.offset) {
                raw[j] = raw[j - gap];
                j -= gap;
            }
            raw[j] = tmp;
        }
    }
}

int KeRelocBuilderFinish(struct module_reloc_builder* b, struct module* mod) {
    if (b->count == 0) {
        KeRelocBuilderAbort(b);         /* (nothing is held but the room) */
        return 0;
    }

    size_t pages = (b->image_size + PAGE_SIZE - 1) / PAGE_SIZE;
    struct module_reloc* relocs = AllocHeap((size_t) b->count * sizeof(struct module_reloc));
    uint32_t* page_relocs = AllocHeap((pages + 1) * sizeof(uint32_t));
    struct module_fixup* fixups = AllocHeap((size_t) b->num_fixups * sizeof(struct module_fixup));
    if (relocs == NULL || page_relocs == NULL || fixups == NULL) {
        if (relocs != NULL)         FreeHeap(relocs);
        if (page_relocs != NULL)    FreeHeap(page_relocs);
        if (fixups != NULL)         FreeHeap(fixups);
        KeRelocBuilderAbort(b);
        return ENOMEM;
    }

    KeSortRawRelocations(b->raw, b->count);
    int next = 0;
    for (size_t page = 0; page <= pages; ++page) {
        while (next < b->count && b->raw[next].offset / PAGE_SIZE < page) {
            ++next;
        }
        page_relocs[page] = (uint32_t) next;
    }
    for (int i = 0; i < b->count; ++i) {
        relocs[i].page_offset = (uint16_t) (b->raw[i].offset % PAGE_SIZE);
        relocs[i].fixup = b->raw[i].fixup;
    }
    memcpy(fixups, b->fixups, (size_t) b->num_fixups * sizeof(struct module_fixup));

    mod->relocs = relocs;
    mod->num_relocs = b->count;
    mod->page_relocs = page_relocs;
    mod->fixups = fixups;
    mod->num_fixups = b->num_fixups;

    /* The module has the atoms' references (in `fixups`) now. */
    FreeHeap(b->raw);
    FreeHeap(b->fixups);
    memset(b, 0, sizeof(*b));
    return 0;
}

/* ---- Relocation ------------------------------------------------------------------------ */

/*
 * What a module's file says is relocated is, for each place to patch, a symbol and a way of using it. Its value
 * (S) is worked out once, when the instance is made (so that the pages can be relocated, as they come in,
 * without anything that can fail to be found), and the pages are patched by the page loader.
 */

/* An import is looked for in what the module depends on (which includes the kernel), in the order it asked for them. */
static bool KeResolveImport(struct module_instance* inst, modsymatom_t atom, size_t* out) {
    for (int i = 0; i < inst->mod->num_dependencies; ++i) {
        struct module_instance* dep = inst->open_deps[i];
        struct module_sym_entry* found = KeFindModuleSymbol(dep->mod, atom);
        if (found != NULL) {
            /* For usermode, one that is in the kernel's (or a driver's) address space is only there if it is 'userexec'. */
            size_t addr = KeSymbolAddressFor(inst, dep, found);
            if (addr != 0) {
                *out = addr;
                return true;
            }
        }
    }
    return false;
}

/* Works out S, for a symbol that is `flags` (MODRELOC_...) and `sym` (the atom, or the value, as in module_fixup). Needs `open_deps` and `reloc_base`. */
static int KeGetFixupSymbolValue(struct module_instance* inst, uint8_t flags, size_t sym, size_t* out) {
    size_t value = 0;
    if (flags & MODRELOC_IMPORT) {
        if (!KeResolveImport(inst, (modsymatom_t) sym, &value)) {
            if (!(flags & MODRELOC_WEAK)) {
                char name[64];
                if (!KeGetModuleSymbolNameAtomName((modsymatom_t) sym, name, sizeof(name))) {
                    strcpy(name, "(unnamed)");
                }
                KeLogPrintf("Module %s: can't find the symbol %s\n", inst->mod->module_name, name);
                return ENOENT;
            }
            value = 0;
        }
    } else if (flags & MODRELOC_LOCAL) {
        value = inst->reloc_base + sym;
    } else if (flags & MODRELOC_ABSOLUTE) {
        value = sym;
    }
    *out = value;
    return 0;
}

static int KeComputeRelocationValues(struct module_instance* inst) {
    struct module* mod = inst->mod;
    if (mod->num_fixups == 0) {
        return 0;
    }
    inst->fixup_values = AllocHeap(mod->num_fixups * sizeof(size_t));
    if (inst->fixup_values == NULL) {
        return ENOMEM;
    }
    for (int i = 0; i < mod->num_fixups; ++i) {
        int res = KeGetFixupSymbolValue(inst, mod->fixups[i].flags, mod->fixups[i].value, &inst->fixup_values[i]);
        if (res != 0) {
            return res;
        }
    }
    return 0;
}

/* Values in the image are in the target's byte order, which is little endian. */
static size_t KeLoadLittleEndian(const uint8_t* where, size_t bytes) {
    size_t value = 0;
    for (size_t i = 0; i < bytes; ++i) {
        value |= (size_t) where[i] << (8 * i);
    }
    return value;
}

static void KeStoreLittleEndian(uint8_t* where, size_t bytes, size_t value) {
    for (size_t i = 0; i < bytes; ++i) {
        where[i] = (uint8_t) (value >> (8 * i));
    }
}

export int KeApplyRelocation(struct module_instance* inst, struct module_reloc_entry* reloc) {
    if (inst == NULL || reloc == NULL || inst->mod->builtin) {
        return EINVAL;
    }
    size_t bytes = ArchGetRelocationSize(reloc->mode);
    if (bytes == 0 || bytes > sizeof(size_t) || reloc->offset > inst->mod->image_size 
            || bytes > inst->mod->image_size - reloc->offset) {
        return EINVAL;
    }

    size_t symbol;
    int res = KeGetFixupSymbolValue(inst, reloc->flags, (reloc->flags & MODRELOC_IMPORT) ? (size_t) reloc->sym_name : reloc->sym_value, &symbol);
    if (res != 0) {
        return res;
    }

    uint8_t* where = (uint8_t*) (inst->reloc_base + reloc->offset);
    size_t result;
    if (!ArchComputeRelocation(reloc->mode, symbol, inst->reloc_base, reloc->offset, KeLoadLittleEndian(where, bytes), &result)) {
        return EINVAL;
    }
    KeStoreLittleEndian(where, bytes, result);
    return 0;
}

static int KeReadFileBytes(struct file* file, size_t offset, void* buffer, size_t bytes) {
    struct aio aio;
    struct transfer tr = KeCreateKernelTransfer(buffer, bytes, offset, TRANSFER_READ);
    KeCreateIO(&aio, file, tr, NULL, NULL);
    int res = KeReadFile(&aio);
    if (res == 0) {
        res = KeWaitIO(&aio, TIMEOUT_INFINITE);
    }
    return res;
}

/* `bytes` bytes at `offset` in what the module is made of: the file, or the decompressed image if it is CPZ. */
static int KeReadModuleBytes(struct module* mod, size_t offset, void* buffer, size_t bytes) {
    if (mod->cpz != NULL) {
        return KeReadCpzImageBytes(mod->cpz, offset, buffer, bytes);
    }
    return KeReadFileBytes(mod->file, offset, buffer, bytes);
}

/* What the file has at `vaddr` (in the image), `bytes` of it, which is all in one segment. Past what is in the file, it is zeroes. */
static int KeReadImageBytes(struct module* mod, size_t vaddr, uint8_t* buffer, size_t bytes) {
    memset(buffer, 0, bytes);
    for (int i = 0; i < mod->num_segments; ++i) {
        const struct module_segment* seg = &mod->segments[i];
        if (vaddr < seg->vaddr || vaddr - seg->vaddr >= seg->mem_size) {
            continue;
        }
        size_t seg_offset = vaddr - seg->vaddr;
        if (seg_offset >= seg->file_size) {
            return 0;
        }
        size_t from_file = seg->file_size - seg_offset;
        if (from_file > bytes) {
            from_file = bytes;
        }
        return KeReadModuleBytes(mod, seg->file_offset + seg_offset, buffer, from_file);
    }
    return 0;
}

/*
 * Relocates the page of the image that starts at `page_vaddr`, whose `page` has what is in the file. Anything that 
 * starts on the page before it or runs over onto the next is done as far as it is on this one, so every 
 * page can be done without the others.
 */
static int KeRelocateImagePage(struct module_instance* inst, size_t page_vaddr, uint8_t* page) {
    struct module* mod = inst->mod;
    if (mod->page_relocs == NULL || page_vaddr >= mod->image_size) {
        return 0;
    }
    size_t page_index = page_vaddr / PAGE_SIZE;
    int first = (int) mod->page_relocs[page_index];             /* the first that starts on this page */
    int end = (int) mod->page_relocs[page_index + 1];

    /* And any that start at the end of the page before and carry on into this one: they are the last of that page's. */
    int start = first;
    if (page_index > 0) {
        int earliest = (int) mod->page_relocs[page_index - 1];
        while (start > earliest && (size_t) mod->relocs[start - 1].page_offset + sizeof(size_t) > PAGE_SIZE) {
            --start;
        }
    }

    for (int i = start; i < end; ++i) {
        const struct module_reloc* reloc = &mod->relocs[i];
        const struct module_fixup* fixup = &mod->fixups[reloc->fixup];
        size_t offset = (i < first ? page_vaddr - PAGE_SIZE : page_vaddr) + reloc->page_offset;
        size_t page_end = page_vaddr + PAGE_SIZE;

        size_t bytes = ArchGetRelocationSize(fixup->mode);
        if (bytes == 0 || bytes > sizeof(size_t)) {
            return EINVAL;
        }
        if (offset + bytes <= page_vaddr) {
            continue;       /* ends before the page */
        }

        uint8_t original[sizeof(size_t)];
        if (offset >= page_vaddr && offset + bytes <= page_end) {
            memcpy(original, &page[offset - page_vaddr], bytes);
        } else {
            int res = KeReadImageBytes(mod, offset, original, bytes);
            if (res != 0) {
                return res;
            }
        }

        size_t result;
        if (!ArchComputeRelocation(fixup->mode, inst->fixup_values[reloc->fixup], inst->reloc_base, offset,
                                   KeLoadLittleEndian(original, bytes), &result)) {
            return EINVAL;
        }
        uint8_t patched[sizeof(size_t)];
        KeStoreLittleEndian(patched, bytes, result);
        for (size_t b = 0; b < bytes; ++b) {
            size_t at = offset + b;
            if (at >= page_vaddr && at < page_end) {
                page[at - page_vaddr] = patched[b];
            }
        }
    }
    return 0;
}

static int KeRelocatableReloadInner(size_t frame, struct virt_loader* vr, struct page_origin* po);

indirect export int KeRelocatableReload(size_t frame, struct virt_loader* vr, struct page_origin* po) {
    PROF(reloc_b, po->file_offset, vr->context_s);
    int res = KeRelocatableReloadInner(frame, vr, po);
    PROF(reloc_e, po->file_offset, res);
    return res;
}

static int KeRelocatableReloadInner(size_t frame, struct virt_loader* vr, struct page_origin* po) {
    KeEnsureKernelStackCritical(2048);
    struct module_instance* inst = vr->context_p;
    if (inst == NULL || vr->context_s >= (size_t) inst->mod->num_segments || !po->is_file) {
        return EINVAL;
    }
    const struct module_segment* seg = &inst->mod->segments[vr->context_s];
    size_t first_offset = KeSegmentFileOffsetOfFirstPage(seg);
    if (po->file_offset < first_offset || (po->file_offset - first_offset) / PAGE_SIZE >= KeSegmentPages(seg)) {
        return EINVAL;
    }
    size_t page_vaddr = KeSegmentFirstPage(seg) + (po->file_offset - first_offset);

    uint8_t* page = VmmMapFrame(frame);
    if (page == NULL) {
        return ENOMEM;
    }
    memset(page, 0, PAGE_SIZE);

    /* Only what the segment has in the file goes in: the rest of the page is zeroes (the bss, and anything
     * before or after the segment), and not whatever else the file has there. */
    size_t from = seg->vaddr > page_vaddr ? seg->vaddr : page_vaddr;
    size_t to = seg->vaddr + seg->file_size;
    if (to > page_vaddr + PAGE_SIZE) {
        to = page_vaddr + PAGE_SIZE;
    }
    int res = 0;
    if (from < to && inst->mod->cpz != NULL) {
        /*
         * The page is the image's page that holds those bytes (KeCreateModuleFromFile() has checked that the
         * file offsets line up with the addresses), so it is expanded straight into the frame, and then what isn't
         * this segment's (the end of the segment before, the start of the one after) is cleared again.
         */
        res = KeReadCpzImagePage(inst->mod->cpz, (seg->file_offset + (from - seg->vaddr)) / PAGE_SIZE, page);
        if (res == 0) {
            memset(page, 0, from - page_vaddr);
            memset(page + (to - page_vaddr), 0, PAGE_SIZE - (to - page_vaddr));
        }
    } else if (from < to) {
        res = KeReadFileBytes(po->file, seg->file_offset + (from - seg->vaddr), page + (from - page_vaddr), to - from);
    }
    if (res == 0) {
        res = KeRelocateImagePage(inst, page_vaddr, page);
    }
    if (res == 0 && inst->mod->num_indirect_entries != 0) {
        ArchPatchIndirectEntries(page, page_vaddr, PAGE_SIZE, inst->mod->indirect_entries, 
                                 (size_t) inst->mod->num_indirect_entries);
    }
    VmmUnmapFrame(page);
    return res;
}

/* ---- Putting an instance into memory ------------------------------------------------------ */

static void KeMakeSegmentLoader(struct module_instance* inst, int segment, struct virt_loader* loader) {
    loader->reload_func = KeRelocatableReload;
    loader->unmap_func = NULL;
    loader->context_s = (size_t) segment;
    loader->context_p = inst;
}

static int KeGetSegmentPageFlags(struct vas* vas, const struct module_segment* seg) {
    return ((seg->flags & MODSEG_WRITE) ? VP_WRITE : 0)
         | ((seg->flags & MODSEG_EXEC) ? VP_EXEC : 0)
         | (vas != KeGetKernelVas() ? VP_USER : 0);
}

/*
 * What is the same in every address space that the instance is in (the segments that can't be written to) is 
 * made once, here, so that each is loaded and relocated once, and shared. The others are made for each.
 */
static pageable int KeCreateSegmentOrigins(struct module_instance* inst) {
    struct module* mod = inst->mod;
    inst->seg_origins = AllocHeap(mod->num_segments * sizeof(struct page_origin**));
    if (inst->seg_origins == NULL) {
        return ENOMEM;
    }
    memset(inst->seg_origins, 0, mod->num_segments * sizeof(struct page_origin**));

    for (int i = 0; i < mod->num_segments; ++i) {
        const struct module_segment* seg = &mod->segments[i];
        if (seg->flags & MODSEG_WRITE) {
            continue;
        }
        struct virt_loader loader;
        KeMakeSegmentLoader(inst, i, &loader);
        inst->seg_origins[i] = KeCreateFileOrigins(mod->file, KeSegmentFileOffsetOfFirstPage(seg), KeSegmentPages(seg), &loader);
        if (inst->seg_origins[i] == NULL) {
            return ENOMEM;
        }
    }
    return 0;
}

/*
 * What is not marked pageable (see driver.ld) is locked, which means that it is read in and pinned as soon as the
 * instance is mapped, and is not let go until it is unmapped. It can't be left to be loaded when it is first used:
 * a driver has things that run where a page fault can't be served (an interrupt handler can't wait for the disk, and
 * the disk's own interrupt can't come while it is in one), and what they use has to be there already.
 *
 * Only for the kernel's address space. Everything else (a user program's libraries) is paged as it is used.
 */
static bool KeIsSegmentPinned(struct vas* vas, const struct module_segment* seg) {
    return vas == KeGetKernelVas() && !(seg->flags & MODSEG_PAGEABLE);
}

static pageable void KeUnpinSegments(struct vas* vas, struct module_instance* inst, int count) {
    struct module* mod = inst->mod;
    for (int i = 0; i < count; ++i) {
        const struct module_segment* seg = &mod->segments[i];
        if (KeIsSegmentPinned(vas, seg)) {
            KeUnwireVirt((void*) (inst->reloc_base + KeSegmentFirstPage(seg)), KeSegmentPages(seg) * PAGE_SIZE);
        }
    }
}

/* Makes the pages of the image exist in `vas` (they are loaded as they are used, except for those that are pinned,
 * see above). The address space has to be reserved. */
static pageable no_inline int KeMapInstance(struct vas* vas, struct module_instance* inst) {
    struct module* mod = inst->mod;
    for (int i = 0; i < mod->num_segments; ++i) {
        const struct module_segment* seg = &mod->segments[i];
        size_t pages = KeSegmentPages(seg);
        size_t where = inst->reloc_base + KeSegmentFirstPage(seg);
        int flags = KeGetSegmentPageFlags(vas, seg);

        int res;
        if (inst->seg_origins[i] != NULL) {
            res = KeMapOriginsAt(vas, where, inst->seg_origins[i], pages, flags);
        } else {
            struct virt_loader loader;
            KeMakeSegmentLoader(inst, i, &loader);
            res = KeMapFileMemoryAt(vas, where, mod->file, KeSegmentFileOffsetOfFirstPage(seg), pages * PAGE_SIZE, flags, &loader);
        }
        if (res == 0 && KeIsSegmentPinned(vas, seg)) {
            res = KeWireVirt((void*) where, pages * PAGE_SIZE);
            if (res != 0) {
                KeUnmapMemoryAt(vas, where, pages * PAGE_SIZE);
            }
        }
        if (res != 0) {
            KeUnpinSegments(vas, inst, i);
            for (int j = 0; j < i; ++j) {
                KeUnmapMemoryAt(vas, inst->reloc_base + KeSegmentFirstPage(&mod->segments[j]), KeSegmentPages(&mod->segments[j]) * PAGE_SIZE);
            }
            return res;
        }
    }
    return 0;
}

static pageable no_inline void KeUnmapInstance(struct vas* vas, struct module_instance* inst) {
    struct module* mod = inst->mod;
    KeUnpinSegments(vas, inst, mod->num_segments);
    for (int i = 0; i < mod->num_segments; ++i) {
        KeUnmapMemoryAt(vas, inst->reloc_base + KeSegmentFirstPage(&mod->segments[i]), KeSegmentPages(&mod->segments[i]) * PAGE_SIZE);
    }
}

/* ---- Versions ----------------------------------------------------------------- */

export uint16_t KeGetModuleMajorVersion(struct module_instance* mod) {
    return mod->mod->major_ver;
}

export uint16_t KeGetModuleMinorVersion(struct module_instance* mod) {
    return mod->mod->minor_ver;
}

bool KeIsMatchingModuleVersion(struct module* mod, int ver_mode, uint16_t major, uint16_t minor) {
    uint16_t mod_maj = mod->major_ver;
    uint16_t mod_min = mod->minor_ver;
    if (ver_mode == MODVER_ANY) {
        return true;
    } else if (ver_mode == MODVER_EXACT) {
        return mod_maj == major && mod_min == minor;
    } else if (ver_mode == MODVER_THIS_OR_HIGHER) {
        return mod_maj >= major || (mod_maj == major && mod_min >= minor);
    } else if (ver_mode == MODVER_EXACT_MAJOR_OR_HIGHER_MINOR) {
        return mod_maj == major && mod_min >= minor;
    } else {
        return false;
    }
}

/* ---- Creating modules ---------------------------------------------------------- */

static char KeFoldAscii(char c) {
    return (c >= 'a' && c <= 'z') ? (char) (c - 'a' + 'A') : c;
}

/* File names aren't case sensitive, so neither are the names of modules. */
static bool KeIsSameModuleName(const char* a, const char* b) {
    while (*a && *b) {
        if (KeFoldAscii(*a) != KeFoldAscii(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == *b;
}

/* The file's name without its directory or its extension: "drv0:/SYSTEM/FOO.DLL" -> "FOO". */
static pageable char* KeModuleNameFromPath(const char* path) {
    const char* start = path;
    for (const char* p = path; *p; ++p) {
        if (*p == '/' || *p == '\\' || *p == ':') {
            start = p + 1;
        }
    }
    size_t len = strlen(start);
    for (size_t i = len; i > 0; --i) {
        if (start[i - 1] == '.') {
            len = i - 1;
            break;
        }
    }
    char* name = AllocHeap(len + 1);
    if (name != NULL) {
        memcpy(name, start, len);
        name[len] = 0;
    }
    return name;
}

/*
 * Everything is linked to the kernel (it is what a module gets what it calls in the kernel from), whether the 
 * file says so or not, as a file can't list something that is not a file. (It ends up last, so anything that the 
 * module asked for gets looked in first.)
 */
static pageable int KeAddImplicitKernelDependency(struct module* mod) {
    for (int i = 0; i < mod->num_dependencies; ++i) {
        if (KeIsSameModuleName(mod->dependencies[i].name, "KERNEL")) {
            return 0;
        }
    }
    struct module_deps* deps = AllocHeap((mod->num_dependencies + 1) * sizeof(struct module_deps));
    char* name = KeStrdup("KERNEL");
    if (deps == NULL || name == NULL) {
        if (deps != NULL)   FreeHeap(deps);
        if (name != NULL)   FreeHeap(name);
        return ENOMEM;
    }
    if (mod->num_dependencies > 0) {
        memcpy(deps, mod->dependencies, mod->num_dependencies * sizeof(struct module_deps));
        FreeHeap(mod->dependencies);
    }
    deps[mod->num_dependencies].name = name;
    deps[mod->num_dependencies].ver_mode = MODVER_ANY;
    deps[mod->num_dependencies].major_ver = 0;
    deps[mod->num_dependencies].minor_ver = 0;
    mod->dependencies = deps;
    mod->num_dependencies++;
    return 0;
}

/*
 * Reads where the module's 'indirect' functions are. The linker script makes a table of them, between two symbols 
 * (which the module has to have not hidden, to be found here). The entries in the file are as linked, which is how 
 * KeRelocatableReload() wants them.
 */
static int KeLoadModuleIndirectEntries(struct module* mod) {
    if (!ArchPatchesIndirectEntries()) {
        return 0;       /* nothing is done to the pads as the pages are loaded, so there is no need to know where they are */
    }
    modsymatom_t start_atom = KeFindModuleSymbolNameAtom("__start___patchable_function_entries");
    modsymatom_t stop_atom = KeFindModuleSymbolNameAtom("__stop___patchable_function_entries");
    if (start_atom == MODSYMATOM_NONE || stop_atom == MODSYMATOM_NONE) {
        return 0;
    }
    struct module_sym_entry* start = KeFindModuleSymbol(mod, start_atom);
    struct module_sym_entry* stop = KeFindModuleSymbol(mod, stop_atom);
    if (start == NULL || stop == NULL || stop->address <= start->address) {
        return 0;
    }

    size_t bytes = stop->address - start->address;
    if (bytes % sizeof(size_t) != 0 || bytes > mod->image_size) {
        return ENOEXEC;
    }
    mod->indirect_entries = AllocHeap(bytes);
    if (mod->indirect_entries == NULL) {
        return ENOMEM;
    }
    int res = KeReadImageBytes(mod, start->address, (uint8_t*) mod->indirect_entries, bytes);
    if (res != 0) {
        FreeHeap(mod->indirect_entries);
        mod->indirect_entries = NULL;
        return res;
    }
    mod->num_indirect_entries = (int) (bytes / sizeof(size_t));
    return 0;
}

/*
 * Reads a module in. It isn't on the list yet. Returns it with the one reference that is the caller's.
 */
static int KeCreateModuleFromFile(const char* path, struct module** out) {
    struct file* file;
    int res = KeOpenFile(path, O_RDONLY, 0, &file);
    if (res != 0) {
        return res;
    }

    struct module* mod = AllocHeap(sizeof(struct module));
    if (mod == NULL) {
        KeDerefObject(file);
        return ENOMEM;
    }
    memset(mod, 0, sizeof(struct module));
    KeInitObject(mod, OBJ_MODULE);
    mod->file = file;               /* the module's now, so the cleanup gives it back */

    mod->path = KeStrdup(path);
    if (mod->path == NULL) {
        KeDerefObject(mod);
        return ENOMEM;
    }

    /* A CPZ file (see cpz.h) is the module compressed a page at a time; the name is no hint, so it is the signature. */
    res = KeOpenCpzImageIfCpz(file, &mod->cpz);
    if (res != 0) {
        KeDerefObject(mod);
        return res == EINVAL ? ENOEXEC : res;
    }

    /* What gets loaded, what is relocated and what it needs, and its name if it says. */
    res = ArchLoadModuleInfo(file, mod->cpz, mod);
    if (res != 0) {
        KeDerefObject(mod);
        return res;
    }
    if (mod->cpz != NULL) {
        /* Pages are expanded whole, so a page of the image has to be the same page of the segment. (The linker
         * script and every linker that makes a loadable file keep to this.) */
        for (int i = 0; i < mod->num_segments; ++i) {
            if (((mod->segments[i].file_offset ^ mod->segments[i].vaddr) & (PAGE_SIZE - 1)) != 0) {
                KeDerefObject(mod);
                return ENOEXEC;
            }
        }
    }
    if (mod->module_name == NULL) {
        mod->module_name = KeModuleNameFromPath(path);
        if (mod->module_name == NULL) {
            KeDerefObject(mod);
            return ENOMEM;
        }
    }

    /* TODO: the version isn't in the file format yet. */
    mod->major_ver = 1;
    mod->minor_ver = 0;

    res = KeAddImplicitKernelDependency(mod);
    if (res != 0) {
        KeDerefObject(mod);
        return res;
    }
    PROF(symload_b, 0, 0);
    res = ArchLoadSymbols(file, mod->cpz, false, &mod->symbols, &mod->num_symbols);
    PROF(symload_e, mod->num_symbols, res);
    if (res != 0) {
        mod->symbols = NULL;
        mod->num_symbols = 0;
        KeDerefObject(mod);
        return res;
    }
    KeSortModuleSymbols(mod->symbols, mod->num_symbols);

    res = KeLoadModuleIndirectEntries(mod);
    if (res != 0) {
        KeDerefObject(mod);
        return res;
    }

    *out = mod;
    return 0;
}

/* ---- The list of modules --------------------------------------------------------- */

static no_inline struct module* KeFindLoadedModuleByPath(const char* path) {
    KeAcquireSpinlock(&modlock);
    struct module* curr = module_list_head;
    while (curr) {
        if (!curr->builtin && !strcmp(curr->path, path)) {
            KeRefObject(curr);      /* the list has one, so it is not going away */
            break;
        }
        curr = curr->next;
    }
    KeReleaseSpinlock(&modlock);
    return curr;
}

/* Of the loaded modules with this name, the one with the highest version that is acceptable. */
static no_inline struct module* KeFindLoadedModuleByName(const char* name, int ver_mode, uint16_t major, uint16_t minor) {
    KeAcquireSpinlock(&modlock);
    struct module* best = NULL;
    for (struct module* curr = module_list_head; curr != NULL; curr = curr->next) {
        if (!KeIsSameModuleName(curr->module_name, name) || !KeIsMatchingModuleVersion(curr, ver_mode, major, minor)) {
            continue;
        }
        if (best == NULL || curr->major_ver > best->major_ver
                || (curr->major_ver == best->major_ver && curr->minor_ver > best->minor_ver)) {
            best = curr;
        }
    }
    if (best != NULL) {
        KeRefObject(best);
    }
    KeReleaseSpinlock(&modlock);
    return best;
}

/*
 * Puts a new module on the list, unless someone else got the same file on there first (we would have both
 * read it in at once), in which case ours is thrown away. Takes the caller's reference, and gives back one
 * to whichever is on the list.
 */
static no_inline struct module* KePublishModule(struct module* mod) {
    KeAcquireSpinlock(&modlock);
    for (struct module* curr = module_list_head; curr != NULL; curr = curr->next) {
        if (!curr->builtin && !strcmp(curr->path, mod->path)) {
            KeRefObject(curr);
            KeReleaseSpinlock(&modlock);
            KeDerefObject(mod);
            return curr;
        }
    }
    KeRefObject(mod);       /* the list's: modules aren't unloaded, so as to not read them again */
    mod->next = module_list_head;
    module_list_head = mod;
    KeReleaseSpinlock(&modlock);
    return mod;
}

/* ---- Instances ---------------------------------------------------------------------- */

/* modlock must be held. */
static struct module_instance_use* KeFindInstanceUse(struct module_instance* inst, struct vas* vas) {
    for (struct module_instance_use* use = inst->uses; use != NULL; use = use->next) {
        if (use->vas == vas) {
            return use;
        }
    }
    return NULL;
}

/* modlock must be held. An instance is only listed while it has uses (see module.h). */
static void KeListInstanceLocked(struct module_instance* inst) {
    if (!inst->listed) {
        inst->listed = true;
        inst->next_instance = inst->mod->instances;
        inst->mod->instances = inst;
        KeRefObject(inst);
    }
}

/* modlock must be held. The reference that the list had is not given back: that is up to the caller, once the lock is dropped. */
static void KeUnlistInstanceLocked(struct module_instance* inst) {
    struct module_instance** link = &inst->mod->instances;
    while (*link != inst) {
        link = &(*link)->next_instance;
    }
    *link = inst->next_instance;
    inst->next_instance = NULL;
    inst->listed = false;
}

/* The `n`th instance on the list with a reference taken on it, or NULL if there aren't that many. */
static no_inline struct module_instance* KeRefNthInstance(struct module* mod, int n) {
    KeAcquireSpinlock(&modlock);
    struct module_instance* inst = mod->instances;
    while (inst != NULL && n > 0) {
        inst = inst->next_instance;
        --n;
    }
    if (inst != NULL) {
        KeRefObject(inst);
    }
    KeReleaseSpinlock(&modlock);
    return inst;
}

static void KeUnreserveInstance(struct vas* vas, struct module_instance* inst);

/*
 * The address space that an instance of `mod` at `base` takes in `vas`. A program isn't in the part that is allocated from
 * (it is at ARCH_USER_APP_BASE, where nothing else is put), so all there is to do is see that nothing is there.
 * Returns 0, EALREADY if it isn't free, or ENOMEM.
 */
static int KeTakeInstanceRange(struct vas* vas, const struct module* mod, size_t base) {
    if (mod->fixed) {
        return KeIsVirtRangeUnmapped(vas, mod->image_start, mod->image_size - mod->image_start) ? 0 : EALREADY;
    }
    int res = KeAllocParticularVirtRange(vas->va, base, mod->image_size);
    return res == 0 ? 0 : (res == ENOMEM ? ENOMEM : EALREADY);
}

static void KeGiveInstanceRange(struct vas* vas, const struct module* mod, size_t base) {
    if (!mod->fixed) {
        KeFreeVirtEx(vas->va, base, mod->image_size);
    }
}

/*
 * The user address space `vas` using `inst`, which is in the kernel's address space (the kernel, or a driver), is only
 * a matter of having its aliases mapped. It is counted in the same way as for any other.
 */
static int KeReserveAliasUse(struct vas* vas, struct module_instance* inst) {
    int res = KeEnsureAliases(inst);
    if (res != 0) {
        return res;
    }
    struct module_instance_use* new_use = AllocHeap(sizeof(struct module_instance_use));
    if (new_use == NULL) {
        return ENOMEM;
    }

    KeAcquireSpinlock(&modlock);
    struct module_instance_use* use = KeFindInstanceUse(inst, vas);
    if (use != NULL) {
        use->count++;
        KeReleaseSpinlock(&modlock);
        FreeHeap(new_use);
        return 0;
    }
    KeReleaseSpinlock(&modlock);

    /* (As with any other, two threads opening the same thing in the same address space at once can lose: one gets an error.) */
    res = KeMapAliases(vas, inst);
    if (res != 0) {
        FreeHeap(new_use);
        return res;
    }

    KeRefObject(inst);              /* the use keeps it for as long as the aliases are mapped */
    new_use->vas = vas;
    new_use->count = 1;
    KeAcquireSpinlock(&modlock);
    new_use->next = inst->uses;
    inst->uses = new_use;
    KeReleaseSpinlock(&modlock);
    return 0;
}

static void KeUnreserveAliasUse(struct vas* vas, struct module_instance* inst) {
    KeAcquireSpinlock(&modlock);
    struct module_instance_use** link = &inst->uses;
    while (*link != NULL && (*link)->vas != vas) {
        link = &(*link)->next;
    }
    struct module_instance_use* use = *link;
    if (use == NULL || --use->count > 0) {
        KeReleaseSpinlock(&modlock);
        return;
    }
    *link = use->next;
    KeReleaseSpinlock(&modlock);

    KeUnmapAliases(vas, inst);
    FreeHeap(use);
    KeDerefObject(inst);
}

/*
 * Makes `inst` (and everything it depends on) take up space in `vas`, so that the address space is used the same
 * as it is by wherever else the instance is. Returns 0, EALREADY if what it needs isn't free in `vas`, or ENOMEM.
 * It is counted, so that if it is already there (e.g. two things that depend on the same one) that is fine, and
 * it takes the same number of KeUnreserveInstance() to give it back.
 *
 * If two threads do this for the same instance and address space at once, one can find the range taken by the other
 * and get EALREADY. They can only lose by ending up with a copy of the instance each.
 */
static int KeReserveInstance(struct vas* vas, struct module_instance* inst) {
    if (vas != KeGetKernelVas() && !inst->user) {
        return KeReserveAliasUse(vas, inst);        /* the kernel, or a driver, for usermode */
    }
    if (inst->mod->builtin) {
        return 0;
    }

    struct module_instance_use* new_use = AllocHeap(sizeof(struct module_instance_use));
    if (new_use == NULL) {
        return ENOMEM;
    }

    KeAcquireSpinlock(&modlock);
    struct module_instance_use* use = KeFindInstanceUse(inst, vas);
    if (use != NULL) {
        use->count++;
        KeListInstanceLocked(inst);     /* in case it was just taken off */
        KeReleaseSpinlock(&modlock);
        FreeHeap(new_use);
        return 0;
    }
    KeReleaseSpinlock(&modlock);

    int res = KeTakeInstanceRange(vas, inst->mod, inst->reloc_base);
    if (res != 0) {
        FreeHeap(new_use);
        return res;
    }

    for (int i = 0; i < inst->mod->num_dependencies; ++i) {
        res = KeReserveInstance(vas, inst->open_deps[i]);
        if (res != 0) {
            for (int j = 0; j < i; ++j) {
                KeUnreserveInstance(vas, inst->open_deps[j]);
            }
            KeGiveInstanceRange(vas, inst->mod, inst->reloc_base);
            FreeHeap(new_use);
            return res;
        }
    }

    res = KeMapInstance(vas, inst);
    if (res != 0) {
        for (int j = 0; j < inst->mod->num_dependencies; ++j) {
            KeUnreserveInstance(vas, inst->open_deps[j]);
        }
        KeGiveInstanceRange(vas, inst->mod, inst->reloc_base);
        FreeHeap(new_use);
        return res;
    }

    new_use->vas = vas;
    new_use->count = 1;
    KeAcquireSpinlock(&modlock);
    new_use->next = inst->uses;
    inst->uses = new_use;
    KeListInstanceLocked(inst);
    KeReleaseSpinlock(&modlock);
    return 0;
}

static void KeUnreserveInstance(struct vas* vas, struct module_instance* inst) {
    if (vas != KeGetKernelVas() && !inst->user) {
        KeUnreserveAliasUse(vas, inst);
        return;
    }
    if (inst->mod->builtin) {
        return;
    }

    KeAcquireSpinlock(&modlock);
    struct module_instance_use** link = &inst->uses;
    while (*link != NULL && (*link)->vas != vas) {
        link = &(*link)->next;
    }
    struct module_instance_use* use = *link;
    if (use == NULL || --use->count > 0) {
        KeReleaseSpinlock(&modlock);
        return;
    }
    *link = use->next;
    bool unlist = inst->uses == NULL && inst->listed;
    if (unlist) {
        KeUnlistInstanceLocked(inst);
    }
    KeReleaseSpinlock(&modlock);

    KeUnmapInstance(vas, inst);
    KeGiveInstanceRange(vas, inst->mod, inst->reloc_base);
    FreeHeap(use);
    for (int i = 0; i < inst->mod->num_dependencies; ++i) {
        KeUnreserveInstance(vas, inst->open_deps[i]);
    }
    if (unlist) {
        /* The list's reference. Last, as this can be the end of the instance. */
        KeDerefObject(inst);
    }
}

static int KeOpenModuleByNameInternal(struct vas* vas, const char* name, int ver_mode, uint16_t major,
                                      uint16_t minor, int depth, struct module_instance** out);

/* Puts the first use of a new instance on its list, and the instance on the list of instances. (Locked, as it holds modlock.) */
static no_inline void KeAddNewInstanceUse(struct module_instance* inst, struct module_instance_use* use) {
    KeAcquireSpinlock(&modlock);
    use->next = inst->uses;
    inst->uses = use;
    KeListInstanceLocked(inst);
    KeReleaseSpinlock(&modlock);
}

/* A new instance at a new address. `mod` has to be a loaded module that is not builtin. */
static pageable int KeCreateInstance(struct vas* vas, struct module* mod, int depth, struct module_instance** out) {
    /*
     * A library goes where there is room for it, picked at random (and the instance is then used by every address space where
     * that is free: so it is the one address for as long as there is one instance). A program goes where it was linked to
     * go, which no instance but one for another address space is at, so there isn't a choice to make.
     */
    size_t base = 0;
    if (mod->fixed) {
        int taken = KeTakeInstanceRange(vas, mod, 0);
        if (taken != 0) {
            return taken;
        }
    } else {
        base = KeAllocVirtExRandom(vas->va, mod->image_size);
        if (base == 0) {
            return ENOMEM;
        }
    }
    KeLogPrintf("Creating instance of module %s at: 0x%X\n", mod->module_name, base == 0 ? mod->image_start : base);

    struct module_instance* inst = AllocHeap(sizeof(struct module_instance));
    struct module_instance_use* use = AllocHeap(sizeof(struct module_instance_use));
    if (inst == NULL || use == NULL) {
        if (inst != NULL)   FreeHeap(inst);
        if (use != NULL)    FreeHeap(use);
        KeGiveInstanceRange(vas, mod, base);
        return ENOMEM;
    }
    memset(inst, 0, sizeof(struct module_instance));
    KeInitObject(inst, OBJ_MODULE_INSTANCE);
    KeRefObject(mod);
    inst->mod = mod;
    inst->reloc_base = base;
    inst->user = vas != KeGetKernelVas();

    if (mod->num_dependencies > 0) {
        inst->open_deps = AllocHeap(mod->num_dependencies * sizeof(struct module_instance*));
        if (inst->open_deps == NULL) {
            FreeHeap(use);
            KeGiveInstanceRange(vas, mod, base);
            KeDerefObject(inst);
            return ENOMEM;
        }
        memset(inst->open_deps, 0, mod->num_dependencies * sizeof(struct module_instance*));
    }

    /* Each of these takes up space in `vas` too, and is what gives it back when we are closed. */
    int opened = 0;
    int res = 0;
    for (; opened < mod->num_dependencies; ++opened) {
        const struct module_deps* dep = &mod->dependencies[opened];
        res = KeOpenModuleByNameInternal(vas, dep->name, dep->ver_mode, dep->major_ver, dep->minor_ver,
                                         depth + 1, &inst->open_deps[opened]);
        if (res != 0) {
            break;
        }
    }

    /* Where everything it uses is is now known, so what its relocations come to can be worked out. */
    if (res == 0) {
        res = KeComputeRelocationValues(inst);
    }
    if (res == 0) {
        res = KeCreateSegmentOrigins(inst);
    }
    if (res == 0) {
        res = KeMapInstance(vas, inst);
    }
    if (res != 0) {
        for (int j = 0; j < opened; ++j) {
            KeUnreserveInstance(vas, inst->open_deps[j]);
        }
        FreeHeap(use);
        KeGiveInstanceRange(vas, mod, base);
        KeDerefObject(inst);        /* gives back the references to the ones that were opened */
        return res;
    }

    use->vas = vas;
    use->count = 1;
    KeAddNewInstanceUse(inst, use);

    *out = inst;
    return 0;
}

/* The instance of a module that is in the kernel's address space (there is at most one), with a reference, or NULL. */
static no_inline struct module_instance* KeRefKernelInstance(struct module* mod) {
    struct vas* kvas = KeGetKernelVas();
    KeAcquireSpinlock(&modlock);
    struct module_instance* inst = mod->instances;
    while (inst != NULL && (inst->user || KeFindInstanceUse(inst, kvas) == NULL)) {
        inst = inst->next_instance;
    }
    if (inst != NULL) {
        KeRefObject(inst);
    }
    KeReleaseSpinlock(&modlock);
    return inst;
}

/* One that is already there if it fits, otherwise a new one. */
static pageable int KeInstantiateModule(struct vas* vas, struct module* mod, int depth, struct module_instance** out) {
    if (depth > MODULE_MAX_DEPENDENCY_DEPTH) {
        return ELOOP;
    }
    bool user_vas = vas != KeGetKernelVas();

    if (mod->builtin) {
        /* It is where it is, and is all there is of it: nothing to fit. (For usermode, there are its aliases to map.) */
        struct module_instance* inst = KeRefNthInstance(mod, 0);
        if (inst == NULL) {
            return ENOENT;
        }
        if (user_vas) {
            int res = KeReserveInstance(vas, inst);
            if (res != 0) {
                KeDerefObject(inst);
                return res;
            }
        }
        *out = inst;
        return 0;
    }

    /* A module is for the kernel or for usermode, not both. */
    if (mod->user_image != user_vas) {
        if (!user_vas) {
            return ENOEXEC;
        }
        /*
         * A driver, wanted by something of usermode: the one that is in the kernel, which is what usermode gets
         * (its data is not usermode's to have, so there isn't one of its own). If it isn't loaded, there isn't one.
         */
        struct module_instance* inst = KeRefKernelInstance(mod);
        if (inst == NULL) {
            return ENOENT;
        }
        int res = KeReserveInstance(vas, inst);
        if (res != 0) {
            KeDerefObject(inst);
            return res;
        }
        *out = inst;
        return 0;
    }

    for (int n = 0; ; ++n) {
        struct module_instance* inst = KeRefNthInstance(mod, n);
        if (inst == NULL) {
            break;
        }
        if (inst->user != user_vas) {
            KeDerefObject(inst);
            continue;
        }
        int res = KeReserveInstance(vas, inst);
        if (res == 0) {
            *out = inst;
            return 0;
        }
        KeDerefObject(inst);
        if (res == ENOMEM) {
            return ENOMEM;
        }
    }
    return KeCreateInstance(vas, mod, depth, out);
}

/* ---- The interface ---------------------------------------------------------------- */

#define MODULE_PATH_MAX         64
#define MODULE_LIBRARY_PATH     "drv0:/SYSTEM/"
#define MODULE_LIBRARY_EXT      ".SYS"

/* The path of the library called `name` ("USERENV" is drv0:/SYSTEM/USERENV.SYS). False if it isn't a name that has one. */
static bool KeMakeLibraryPath(const char* name, char* path, size_t size) {
    size_t prefix = sizeof(MODULE_LIBRARY_PATH) - 1;
    size_t ext = sizeof(MODULE_LIBRARY_EXT) - 1;
    size_t len = strlen(name);
    if (len == 0 || len > 16 || prefix + len + ext + 1 > size) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    memcpy(path, MODULE_LIBRARY_PATH, prefix);
    memcpy(path + prefix, name, len);
    memcpy(path + prefix + len, MODULE_LIBRARY_EXT, ext + 1);
    return true;
}

static int KeOpenModuleInternal(struct vas* vas, const char* path, int ver_mode, uint16_t major, uint16_t minor,
                                int depth, struct module_instance** out) {
    if (vas == NULL || path == NULL || out == NULL) {
        return EINVAL;
    }
    int res = KeEnsureKernelStack(2048);
    if (res != 0) {
        return res;
    }

    struct module* mod = KeFindLoadedModuleByPath(path);
    if (mod == NULL) {
        PROF(modload_b, 0, 0);
        int res = KeCreateModuleFromFile(path, &mod);
        PROF(modload_e, 0, res);
        if (res != 0) {
            return res;
        }
        mod = KePublishModule(mod);
    }

    res = ENOENT;
    if (KeIsMatchingModuleVersion(mod, ver_mode, major, minor)) {
        res = KeInstantiateModule(vas, mod, depth, out);
    }
    KeDerefObject(mod);     /* the instance has its own */
    return res;
}

export int KeOpenModule(struct vas* vas, const char* path, int ver_mode, uint16_t major_request,
                        uint16_t minor_request, struct module_instance** out) {
    return KeOpenModuleInternal(vas, path, ver_mode, major_request, minor_request, 0, out);
}

static pageable int KeOpenModuleByNameInternal(struct vas* vas, const char* name, int ver_mode, uint16_t major,
                                               uint16_t minor, int depth, struct module_instance** out) {
    if (vas == NULL || name == NULL || out == NULL) {
        return EINVAL;
    }

    struct module* mod = KeFindLoadedModuleByName(name, ver_mode, major, minor);
    if (mod == NULL) {
        /*
         * For usermode, what isn't loaded yet is looked for where the libraries are (the kernel's drivers are loaded by
         * whoever starts them, and there is nothing to find for one that isn't). It has to be a plain name.
         */
        char path[MODULE_PATH_MAX];
        if (vas == KeGetKernelVas() || !KeMakeLibraryPath(name, path, sizeof(path))) {
            return ENOENT;
        }
        int res = KeOpenModuleInternal(vas, path, ver_mode, major, minor, depth, out);
        return res == ENOENT || res == ENOEXEC ? ENOENT : res;
    }
    int res = KeInstantiateModule(vas, mod, depth, out);
    KeDerefObject(mod);
    return res;
}

export pageable int KeOpenModuleByName(struct vas* vas, const char* name, int ver_mode, uint16_t major_request,
                              uint16_t minor_request, struct module_instance** out) {
    return KeOpenModuleByNameInternal(vas, name, ver_mode, major_request, minor_request, 0, out);
}

export pageable void KeCloseModule(struct vas* vas, struct module_instance* inst) {
    if (inst == NULL) {
        return;
    }
    KeUnreserveInstance(vas, inst);
    KeDerefObject(inst);
}

export pageable int KeLoadUserProgram(struct vas* vas, const char* path, struct module_instance** out, size_t* entry) {
    if (vas == NULL || vas == KeGetKernelVas() || out == NULL || entry == NULL) {
        return EINVAL;
    }
    struct module_instance* inst;
    int res = KeOpenModule(vas, path, MODVER_ANY, 0, 0, &inst);
    if (res != 0) {
        return res;
    }
    size_t start = KeGetModuleEntry(inst);
    if (!inst->mod->fixed || start < inst->mod->image_start || start >= inst->mod->image_size) {
        KeCloseModule(vas, inst);       /* a library, or a program that doesn't start in itself */
        return ENOEXEC;
    }
    *out = inst;
    *entry = start;
    return 0;
}

export size_t KeGetModuleEntry(struct module_instance* inst) {
    return inst->mod->entry == 0 ? 0 : inst->reloc_base + inst->mod->entry;
}

/* No `pageable`: it can be called with the scheduler lock held, so it can't wait for a page. Everything it calls stays resident too. */
export int KeRequestModuleUnload(const void* addr) {
    size_t a = (size_t) addr;
    struct vas* vas = KeGetKernelVas();
    struct module_instance* found = NULL;
    int res = ENOENT;

    KeAcquireSpinlock(&modlock);
    for (struct module* mod = module_list_head; mod != NULL && found == NULL && res == ENOENT; mod = mod->next) {
        if (mod->builtin) {
            continue;
        }
        for (struct module_instance* inst = mod->instances; inst != NULL; inst = inst->next_instance) {
            if (a < inst->reloc_base || a - inst->reloc_base >= mod->image_size || KeFindInstanceUse(inst, vas) == NULL) {
                continue;
            }
            if (inst->unload_requested) {
                res = EALREADY;
            } else {
                inst->unload_requested = true;
                KeRefObject(inst);              /* so that it is still there for whoever gets the message */
                found = inst;
            }
            break;
        }
    }
    KeReleaseSpinlock(&modlock);

    if (found == NULL) {
        return res;
    }
    KePostMessageIrq((struct msg) {
        .type = SYSMSG_UNLOAD_MODULE,
        .p_arg = found
    });
    return 0;
}

export pageable void KeFinishModuleUnload(struct module_instance* inst) {
    KeLogPrintf("Closing the module at 0x%X, as it asked\n", (unsigned) inst->reloc_base);
    KeCloseModule(KeGetKernelVas(), inst);      /* the opener's: see KeRequestModuleUnload() */
    KeDerefObject(inst);                        /* and the one that the request took */
}

/* ---- The kernel ----------------------------------------------------------------------- */

/*
 * KERNEL.SYM: a u16 count, then the address that the offsets are from, then for each symbol a u64 hash
 * and a u16 offset from the address of the one before. The kernel only has hashes, not names.
 */
static int KeReadKernelSymbols(struct file* f, struct module_sym_entry** out_syms, int* out_count) {
    void* initial = KeAllocFileMemory(f, 0, PAGE_SIZE, 0, 0);
    if (initial == NULL) {
        return ENOMEM;
    }
    void* mem = initial;
    int total_symbols = ReadUnaligned16AndAdvance(&mem);
    size_t address = ReadUnalignedSizeT(mem);
    KeFreeMemory(initial, PAGE_SIZE);

    if (total_symbols == 0) {
        return ENOEXEC;
    }
    struct module_sym_entry* syms = AllocHeap(total_symbols * sizeof(struct module_sym_entry));
    if (syms == NULL) {
        return ENOMEM;
    }
    size_t file_size = 2 + sizeof(size_t) + total_symbols * 10;

    void* og_mem = KeAllocFileMemory(f, 0, file_size, 0, 0);
    if (og_mem == NULL) {
        FreeHeap(syms);
        return ENOMEM;
    }
    mem = AddVoidPtr(og_mem, 2 + sizeof(size_t));

    for (int i = 0; i < total_symbols; ++i) {
        uint64_t hash = ReadUnaligned64AndAdvance(&mem);
        uint16_t offset = ReadUnaligned16AndAdvance(&mem);

        address += offset;
        syms[i].sym_name = KeRefModuleSymbolNameAtomHashed(hash);
        syms[i].address = address;
        if (syms[i].sym_name == MODSYMATOM_NONE) {
            for (int j = 0; j < i; ++j) {
                KeDerefModuleSymbolNameAtom(syms[j].sym_name);
            }
            FreeHeap(syms);
            KeFreeMemory(og_mem, file_size);
            return ENOMEM;
        }

        KeLogPrintf("Added symbol: addr 0x%X, hash_low = 0x%X\n", address, (uint32_t) hash);
    }
    KeFreeMemory(og_mem, file_size);

    *out_syms = syms;
    *out_count = total_symbols;
    return 0;
}

struct module_instance* KeLoadKernelModule(void) {
    struct module* mod = KeAllocPermanentHeap(sizeof(struct module));
    struct module_instance* inst = KeAllocPermanentHeap(sizeof(struct module_instance));
    if (mod == NULL || inst == NULL) {
        KePanic(PANIC_OUT_OF_MEMORY);       /* boot time: nothing can be linked without the kernel's symbols */
    }
    memset(mod, 0, sizeof(struct module));
    memset(inst, 0, sizeof(struct module_instance));
    KeInitObject(mod, OBJ_MODULE);
    KeInitObject(inst, OBJ_MODULE_INSTANCE);

    mod->path = "";
    mod->module_name = "KERNEL";
    mod->major_ver = 1;
    mod->minor_ver = 0;
    mod->builtin = true;
    mod->image_size = 0;

    struct file* file;
    int res = KeOpenFile("drv0:/SYSTEM/KERNEL.SYM", O_RDONLY, 0, &file);
    if (res != 0) {
        KePanic(PANIC_BAD_KERNEL);
    }
    res = KeReadKernelSymbols(file, &mod->symbols, &mod->num_symbols);
    KeDerefObject(file);
    if (res != 0) {
        KePanic(PANIC_BAD_KERNEL);
    }
    KeSortModuleSymbols(mod->symbols, mod->num_symbols);

    /* Never unloaded, so these are never cleaned up, and the references here are for good. */
    inst->mod = mod;
    inst->reloc_base = 0;
    inst->listed = true;
    inst->next_instance = NULL;
    mod->instances = inst;

    KeAcquireSpinlock(&modlock);
    mod->next = module_list_head;
    module_list_head = mod;
    KeReleaseSpinlock(&modlock);

    return inst;
}
