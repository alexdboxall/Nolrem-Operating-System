#include <common.h>
#include <elf.h>
#include <assert.h>
#include <vmm.h>
#include <string.h>
#include <module.h>
#include <heap.h>
#include <vfs.h>
#include <cpz.h>
#include <errno.h>
#include <arch.h>
#include <machine/x86.h>

/*
 * Reads what a module file says about how to load it: which parts of the file go where, what has to be
 * relocated and what libraries it needs. (The symbols that it has are done by symbols.c.)
 *
 * It is how it was for the old kernel: the image is linked from 0, so that the addresses in it are what are
 * from where it is loaded; the relocations are in `.rel.dyn`; and are of type R_386_32, R_386_PC32 or
 * R_386_RELATIVE.
 *
 * Everything is read from a mapping of the whole file, which is made by our caller and unmapped when we
 * return (so everything that is kept has to be copied). It might be bogus, so every offset is checked.
 */

#define X86_MAX_IMAGE_SIZE      0x40000000ULL       /* far more than a module is */

static bool x86InFile(size_t size, uint64_t offset, uint64_t length) {
    return offset <= size && length <= size - offset;
}

/* Tables are read in place, so they have to be where a struct of theirs can be (a damaged file may not have them so). */
static bool x86IsAligned(uint64_t offset) {
    return (offset & (sizeof(uint32_t) - 1)) == 0;
}

static uint64_t x86RoundUpToPage(uint64_t value) {
    return (value + PAGE_SIZE - 1) & ~((uint64_t) PAGE_SIZE - 1);
}

/*
 * The segments that are to be loaded, sorted by address. They don't have to start on a page (the file isn't
 * always laid out so), but must be the same distance into one as they are in the file, and don't share any pages,
 * as each page has one set of permissions and is either the same in every address space or not.
 */
static int x86ReadSegments(size_t mem, size_t size, struct module_segment** out_segs, int* out_count, size_t* out_image_size) {
    const struct Elf32_Ehdr* elf_header = (const struct Elf32_Ehdr*) mem;
    if (elf_header->e_phentsize != sizeof(struct Elf32_Phdr) || elf_header->e_phnum == 0 || !x86IsAligned(elf_header->e_phoff)
            || !x86InFile(size, elf_header->e_phoff, (uint64_t) elf_header->e_phnum * sizeof(struct Elf32_Phdr))) {
        return ENOEXEC;
    }
    const struct Elf32_Phdr* phdrs = (const struct Elf32_Phdr*) (mem + elf_header->e_phoff);

    int count = 0;
    for (int i = 0; i < elf_header->e_phnum; ++i) {
        if (phdrs[i].p_type == PHT_LOAD && phdrs[i].p_memsz != 0) {
            ++count;
        }
    }
    if (count == 0) {
        return ENOEXEC;
    }

    struct module_segment* segs = AllocHeap(count * sizeof(struct module_segment));
    if (segs == NULL) {
        return ENOMEM;
    }

    int next = 0;
    for (int i = 0; i < elf_header->e_phnum; ++i) {
        const struct Elf32_Phdr* ph = &phdrs[i];
        if (ph->p_type != PHT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        if (((ph->p_vaddr ^ ph->p_offset) & (PAGE_SIZE - 1)) != 0
                || ph->p_filesz > ph->p_memsz
                || !x86InFile(size, ph->p_offset, ph->p_filesz)
                || x86RoundUpToPage((uint64_t) ph->p_vaddr + ph->p_memsz) > X86_MAX_IMAGE_SIZE
                || ((ph->p_flags & PF_W) && (ph->p_flags & PF_X))) {
            FreeHeap(segs);
            return ENOEXEC;
        }

        /* Insertion sort by address. */
        int at = next++;
        while (at > 0 && segs[at - 1].vaddr > ph->p_vaddr) {
            segs[at] = segs[at - 1];
            --at;
        }
        segs[at].vaddr = ph->p_vaddr;
        segs[at].file_offset = ph->p_offset;
        segs[at].file_size = ph->p_filesz;
        segs[at].mem_size = ph->p_memsz;
        segs[at].flags = ((ph->p_flags & PF_R) ? MODSEG_READ : 0)
                       | ((ph->p_flags & PF_W) ? MODSEG_WRITE : 0)
                       | ((ph->p_flags & PF_X) ? MODSEG_EXEC : 0)
                       | ((ph->p_flags & PF_PAGEABLE) ? MODSEG_PAGEABLE : 0)
                       | ((ph->p_flags & PF_USEREXEC) ? MODSEG_USEREXEC : 0)
                       | ((ph->p_flags & PF_USERIMAGE) ? MODSEG_USERIMAGE : 0);
    }

    for (int i = 1; i < count; ++i) {
        if ((segs[i].vaddr & ~((uint64_t) PAGE_SIZE - 1))
                < x86RoundUpToPage((uint64_t) segs[i - 1].vaddr + segs[i - 1].mem_size)) {
            FreeHeap(segs);
            return ENOEXEC;
        }
    }

    *out_segs = segs;
    *out_count = count;
    *out_image_size = (size_t) x86RoundUpToPage((uint64_t) segs[count - 1].vaddr + segs[count - 1].mem_size);
    return 0;
}

/* The file offset of an address of the image, if it is in what is in the file. */
static bool x86AddressToFileOffset(const struct module_segment* segs, int num_segs, size_t addr, size_t* out) {
    for (int i = 0; i < num_segs; ++i) {
        if (addr >= segs[i].vaddr && addr - segs[i].vaddr < segs[i].file_size) {
            *out = segs[i].file_offset + (addr - segs[i].vaddr);
            return true;
        }
    }
    return false;
}

/* A string from a string table that has to be null terminated inside it, or NULL. */
static const char* x86GetString(size_t mem, size_t size, uint64_t table_offset, uint64_t table_size, uint64_t index) {
    if (index >= table_size || !x86InFile(size, table_offset, table_size)) {
        return NULL;
    }
    const char* str = (const char*) (mem + (size_t) table_offset + (size_t) index);
    uint64_t room = table_size - index;
    for (uint64_t i = 0; i < room; ++i) {
        if (str[i] == 0) {
            return str;
        }
    }
    return NULL;
}

/*
 * The libraries that it needs, and its own name, from the dynamic section. It doesn't have to have one
 * (then there are none). The versions that it needs aren't in a file, so any will do.
 */
static int x86ReadDynamic(size_t mem, size_t size, const struct module_segment* segs, int num_segs,
                          struct module_deps** out_deps, int* out_num_deps, char** out_name) {
    const struct Elf32_Ehdr* elf_header = (const struct Elf32_Ehdr*) mem;
    const struct Elf32_Phdr* phdrs = (const struct Elf32_Phdr*) (mem + elf_header->e_phoff);

    const struct Elf32_Phdr* dyn_ph = NULL;
    for (int i = 0; i < elf_header->e_phnum; ++i) {
        if (phdrs[i].p_type == PHT_DYNAMIC) {
            dyn_ph = &phdrs[i];
            break;
        }
    }
    *out_deps = NULL;
    *out_num_deps = 0;
    *out_name = NULL;
    if (dyn_ph == NULL) {
        return 0;
    }
    if (!x86InFile(size, dyn_ph->p_offset, dyn_ph->p_filesz) || !x86IsAligned(dyn_ph->p_offset)) {
        return ENOEXEC;
    }
    const struct Elf32_Dyn* dyn = (const struct Elf32_Dyn*) (mem + dyn_ph->p_offset);
    size_t num_dyn = dyn_ph->p_filesz / sizeof(struct Elf32_Dyn);

    /* Where the string table is, and how big. */
    size_t strtab_addr = 0;
    size_t strtab_size = 0;
    bool have_strtab = false;
    int needed = 0;
    for (size_t i = 0; i < num_dyn && dyn[i].d_tag != DT_NULL; ++i) {
        if (dyn[i].d_tag == DT_STRTAB) {
            strtab_addr = dyn[i].d_val;
            have_strtab = true;
        } else if (dyn[i].d_tag == DT_STRSZ) {
            strtab_size = dyn[i].d_val;
        } else if (dyn[i].d_tag == DT_NEEDED) {
            ++needed;
        }
    }

    bool have_name = false;
    for (size_t i = 0; i < num_dyn && dyn[i].d_tag != DT_NULL; ++i) {
        if (dyn[i].d_tag == DT_SONAME) {
            have_name = true;
        }
    }
    if (needed == 0 && !have_name) {
        return 0;
    }

    size_t strtab_offset;
    if (!have_strtab || !x86AddressToFileOffset(segs, num_segs, strtab_addr, &strtab_offset)) {
        return ENOEXEC;
    }
    if (strtab_size == 0 || !x86InFile(size, strtab_offset, strtab_size)) {
        return ENOEXEC;
    }

    struct module_deps* deps = NULL;
    if (needed > 0) {
        deps = AllocHeap(needed * sizeof(struct module_deps));
        if (deps == NULL) {
            return ENOMEM;
        }
    }
    int next = 0;
    char* name = NULL;
    int res = 0;

    for (size_t i = 0; i < num_dyn && dyn[i].d_tag != DT_NULL && res == 0; ++i) {
        if (dyn[i].d_tag != DT_NEEDED && dyn[i].d_tag != DT_SONAME) {
            continue;
        }
        const char* str = x86GetString(mem, size, strtab_offset, strtab_size, dyn[i].d_val);
        if (str == NULL) {
            res = ENOEXEC;
            break;
        }
        char* copy = KeStrdup(str);
        if (copy == NULL) {
            res = ENOMEM;
            break;
        }
        if (dyn[i].d_tag == DT_NEEDED) {
            deps[next].name = copy;
            deps[next].ver_mode = MODVER_ANY;
            deps[next].major_ver = 0;
            deps[next].minor_ver = 0;
            ++next;
        } else {
            if (name != NULL) {
                FreeHeap(name);
            }
            name = copy;
        }
    }

    if (res != 0) {
        for (int i = 0; i < next; ++i) {
            FreeHeap(deps[i].name);
        }
        if (deps != NULL)   FreeHeap(deps);
        if (name != NULL)   FreeHeap(name);
        return res;
    }
    *out_deps = deps;
    *out_num_deps = next;
    *out_name = name;
    return 0;
}

/* Whether a relocation of `bytes` at `offset` is inside one of the segments. */
static bool x86IsInSegments(const struct module_segment* segs, int num_segs, uint64_t offset, uint64_t bytes) {
    for (int i = 0; i < num_segs; ++i) {
        if (offset >= segs[i].vaddr && offset + bytes <= (uint64_t) segs[i].vaddr + segs[i].mem_size) {
            return true;
        }
    }
    return false;
}

static bool x86IsDynRelocSection(size_t mem, size_t size, const struct Elf32_Shdr* section_headers,
                                 const struct Elf32_Shdr* shstrtab, const struct Elf32_Shdr* section, const char* wanted) {
    const char* name = x86GetString(mem, size, shstrtab->sh_offset, shstrtab->sh_size, section->sh_name);
    (void) section_headers;
    return name != NULL && !strcmp(name, wanted);
}

/*
 * Everything that `.rel.dyn` has. Only that: a relocatable (non-linked) file has more sections of relocations,
 * but they are not for what is loaded.
 */
static int x86ReadRelocations(size_t mem, size_t size, const struct module_segment* segs, int num_segs,
                              struct module_reloc_builder* builder) {
    const struct Elf32_Ehdr* elf_header = (const struct Elf32_Ehdr*) mem;

    if (elf_header->e_shnum == 0) {
        return 0;
    }
    if (elf_header->e_shentsize != sizeof(struct Elf32_Shdr) || !x86IsAligned(elf_header->e_shoff)
            || !x86InFile(size, elf_header->e_shoff, (uint64_t) elf_header->e_shnum * sizeof(struct Elf32_Shdr))
            || elf_header->e_shstrndx >= elf_header->e_shnum) {
        return ENOEXEC;
    }
    const struct Elf32_Shdr* sections = (const struct Elf32_Shdr*) (mem + elf_header->e_shoff);
    const struct Elf32_Shdr* shstrtab = &sections[elf_header->e_shstrndx];

    /* Pass 1: check them, and count. */
    int total = 0;
    for (int i = 0; i < elf_header->e_shnum; ++i) {
        const struct Elf32_Shdr* section = &sections[i];

        if (section->sh_type == SHT_RELA && x86IsDynRelocSection(mem, size, sections, shstrtab, section, ".rela.dyn")) {
            return ENOEXEC;     /* with an addend: the linker is not meant to make these */
        }
        if (section->sh_type != SHT_REL || !x86IsDynRelocSection(mem, size, sections, shstrtab, section, ".rel.dyn")) {
            continue;
        }
        if (section->sh_entsize != sizeof(struct Elf32_Rel) || section->sh_link >= elf_header->e_shnum
                || !x86InFile(size, section->sh_offset, section->sh_size) || !x86IsAligned(section->sh_offset)) {
            return ENOEXEC;
        }
        const struct Elf32_Shdr* symtab = &sections[section->sh_link];
        if (symtab->sh_entsize != sizeof(struct Elf32_Sym) || symtab->sh_link >= elf_header->e_shnum
                || !x86InFile(size, symtab->sh_offset, symtab->sh_size) || !x86IsAligned(symtab->sh_offset)
                || !x86InFile(size, sections[symtab->sh_link].sh_offset, sections[symtab->sh_link].sh_size)) {
            return ENOEXEC;
        }
        total += section->sh_size / sizeof(struct Elf32_Rel);
    }
    if (total == 0) {
        return 0;
    }

    int res = KeRelocBuilderReserve(builder, total);
    if (res != 0) {
        return res;
    }

    /* Pass 2: read them. */
    for (int i = 0; i < elf_header->e_shnum && res == 0; ++i) {
        const struct Elf32_Shdr* section = &sections[i];
        if (section->sh_type != SHT_REL || !x86IsDynRelocSection(mem, size, sections, shstrtab, section, ".rel.dyn")) {
            continue;
        }
        const struct Elf32_Rel* rels = (const struct Elf32_Rel*) (mem + section->sh_offset);
        size_t count = section->sh_size / sizeof(struct Elf32_Rel);
        const struct Elf32_Shdr* symtab = &sections[section->sh_link];
        const struct Elf32_Shdr* strtab = &sections[symtab->sh_link];
        const struct Elf32_Sym* syms = (const struct Elf32_Sym*) (mem + symtab->sh_offset);
        size_t num_syms = symtab->sh_size / sizeof(struct Elf32_Sym);

        for (size_t r = 0; r < count; ++r) {
            uint8_t type = ELF32_R_TYPE(rels[r].r_info);
            uint32_t sym_index = ELF32_R_SYM(rels[r].r_info);
            if (type == R_386_NONE) {
                continue;
            }
            if (type != R_386_32 && type != R_386_PC32 && type != R_386_RELATIVE) {
                res = ENOEXEC;
                break;
            }
            if (!x86IsInSegments(segs, num_segs, rels[r].r_offset, ArchGetRelocationSize(type))) {
                res = ENOEXEC;
                break;
            }

            /* What S is, and so which fixup it shares with the others like it. */
            uint8_t flags = 0;
            size_t value = 0;
            if (type != R_386_RELATIVE && sym_index != SHN_UNDEF) {
                if (sym_index >= num_syms) {
                    res = ENOEXEC;
                    break;
                }
                const struct Elf32_Sym* sym = &syms[sym_index];
                if (sym->st_shndx == SHN_UNDEF) {
                    const char* name = x86GetString(mem, size, strtab->sh_offset, strtab->sh_size, sym->st_name);
                    if (name == NULL) {
                        res = ENOEXEC;
                        break;
                    }
                    modsymatom_t atom = KeRefModuleSymbolNameAtom(name);
                    if (atom == MODSYMATOM_NONE) {
                        res = ENOMEM;
                        break;
                    }
                    flags = MODRELOC_IMPORT | (ELF32_ST_BIND(sym->st_info) == STB_WEAK ? MODRELOC_WEAK : 0);
                    value = atom;       /* (the builder has the reference now) */
                } else if (sym->st_shndx == SHN_ABS) {
                    flags = MODRELOC_ABSOLUTE;
                    value = sym->st_value;
                } else {
                    flags = MODRELOC_LOCAL;
                    value = sym->st_value;
                }
            }
            res = KeRelocBuilderAdd(builder, rels[r].r_offset, type, flags, value);
            if (res != 0) {
                break;
            }
        }
    }

    if (res != 0) {
        KeRelocBuilderAbort(builder);
    }
    return res;
}

static int x86ReadModuleInfoFromMapping(size_t mem, size_t size, struct module* mod) {
    const struct Elf32_Ehdr* elf_header = (const struct Elf32_Ehdr*) mem;
    if (!x86IsElfValid((struct Elf32_Ehdr*) elf_header)) {
        return ENOEXEC;
    }

    struct module_segment* segs;
    int num_segs;
    size_t image_size;
    int res = x86ReadSegments(mem, size, &segs, &num_segs, &image_size);
    if (res != 0) {
        return res;
    }

    /*
     * What the image is for. A module made for usermode has every segment marked so (a driver has none), and a program is a
     * module that is linked to be above ARCH_USER_APP_BASE, so it is where it is and not relocated. It has to be somewhere
     * that is its to have, and it is the only kind that can be above 0 (the rest are linked from 0 and put where they fit).
     */
    bool user_image = true;
    for (int i = 0; i < num_segs; ++i) {
        if (!(segs[i].flags & MODSEG_USERIMAGE)) {
            user_image = false;
        }
    }
    for (int i = 0; i < num_segs; ++i) {
        /* What usermode runs from a driver is code (not something that can be written to), and a module of usermode has none. */
        if ((segs[i].flags & MODSEG_USEREXEC) && (user_image || (segs[i].flags & MODSEG_WRITE))) {
            FreeHeap(segs);
            return ENOEXEC;
        }
    }
    size_t image_start = segs[0].vaddr & ~((size_t) PAGE_SIZE - 1);
    bool fixed = image_start != 0;
    if (fixed && (!user_image || image_start < ARCH_USER_APP_BASE || image_size > ARCH_USER_APP_LIMIT)) {
        FreeHeap(segs);
        return ENOEXEC;
    }

    struct module_deps* deps;
    int num_deps;
    char* name;
    res = x86ReadDynamic(mem, size, segs, num_segs, &deps, &num_deps, &name);
    if (res != 0) {
        FreeHeap(segs);
        return res;
    }

    struct module_reloc_builder relocs;
    KeRelocBuilderInit(&relocs, image_size);
    res = x86ReadRelocations(mem, size, segs, num_segs, &relocs);
    if (res == 0) {
        res = KeRelocBuilderFinish(&relocs, mod);       /* (on failure, `mod` is as it was) */
    }
    if (res != 0) {
        for (int i = 0; i < num_deps; ++i) {
            FreeHeap(deps[i].name);
        }
        if (deps != NULL)   FreeHeap(deps);
        if (name != NULL)   FreeHeap(name);
        FreeHeap(segs);
        return res;
    }

    mod->segments = segs;
    mod->num_segments = num_segs;
    mod->image_size = image_size;
    mod->image_start = image_start;
    mod->fixed = fixed;
    mod->user_image = user_image;
    mod->entry = elf_header->e_entry;
    mod->dependencies = deps;
    mod->num_dependencies = num_deps;
    mod->module_name = name;
    return 0;
}

int ArchLoadModuleInfo(struct file* file, struct cpz_image* cpz, struct module* mod) {
    size_t size = cpz != NULL ? KeGetCpzImageSize(cpz) : (size_t) file->node->stat.st_size;
    if (size < sizeof(struct Elf32_Ehdr)) {
        return ENOEXEC;
    }

    /* Read only, kernel only, demand loaded (and decompressed, if it is) as we go. */
    void* map = cpz != NULL ? KeAllocCompressedFileMemory(cpz, 0, size, 0) : KeAllocFileMemory(file, 0, size, 0, 0);
    if (map == NULL) {
        return ENOMEM;
    }
    int res = x86ReadModuleInfoFromMapping((size_t) map, size, mod);
    KeFreeMemory(map, size);
    return res;
}
