#include <common.h>
#include <elf.h>
#include <panic.h>
#include <assert.h>
#include <vmm.h>
#include <string.h>
#include <module.h>
#include <heap.h>
#include <vfs.h>
#include <cpz.h>
#include <errno.h>
#include <machine/x86.h>

/* A string in a table, if it is all there (it ends before the table does). The file might say anything. */
static const char* x86StringInTable(const char* table, size_t table_length, size_t index) {
    if (index >= table_length) {
        return NULL;
    }
    for (size_t i = index; i < table_length; ++i) {
        if (table[i] == 0) {
            return table + index;
        }
    }
    return NULL;
}

/*
 * Whether a symbol gets registered. Used by BOTH the counting pass and the
 * registering pass, so they can never disagree about how many symbols there
 * are (the array of them needs the exact count up front).
 */
static bool x86IsVisibleSymbol(const struct Elf32_Sym* symbol, const char* string_table, size_t string_table_length) {
    if (symbol->st_value == 0 || x86StringInTable(string_table, string_table_length, symbol->st_name) == NULL) {
        return false;
    }

    /* Skip "hidden" and "internal" symbols. */
    return (symbol->st_other & 3) == 0;
}

/*
 * Does the actual work on a file that is already mapped read-only at 'mem'.
 * Everything it keeps is copied out (names are given to atoms, which copy or
 * hash them), so the caller is free to unmap afterwards, whether this
 * succeeded or not.
 */
static int x86ReadSymbolsFromMapping(size_t mem, size_t size, bool use_hash, 
                                     struct module_sym_entry** out_symbols, int* out_count) {

    struct Elf32_Ehdr* elf_header = (struct Elf32_Ehdr*) mem;
    if (!x86IsElfValid(elf_header) || elf_header->e_shoff == 0) {
        return ENOEXEC;
    }

    /*
     * Everything below is read straight out of the mapping, so a bogus offset
     * would otherwise run off the end of it and die as a page fault in a
     * non-paged area. Fail with a clear reason instead.
     */
    if ((uint64_t) elf_header->e_shoff + (uint64_t) elf_header->e_shnum * sizeof(struct Elf32_Shdr) > size
            || (elf_header->e_shoff & 3) != 0 || elf_header->e_shentsize != sizeof(struct Elf32_Shdr)
            || elf_header->e_shstrndx >= elf_header->e_shnum) {
        return ENOEXEC;
    }

    struct Elf32_Shdr* section_headers = (struct Elf32_Shdr*) (mem + elf_header->e_shoff);
    struct Elf32_Shdr* shstrtab = &section_headers[elf_header->e_shstrndx];
    if ((uint64_t) shstrtab->sh_offset + shstrtab->sh_size > size) {
        return ENOEXEC;
    }
    const char* section_names = (const char*) (mem + shstrtab->sh_offset);

    size_t symbol_table_offset = 0;
    size_t symbol_table_length = 0;
    size_t string_table_offset = 0;
    size_t string_table_length = 0;

    /*
     * Find the address and size of the symbol and string tables.
     */
    for (int i = 0; i < elf_header->e_shnum; ++i) {
        struct Elf32_Shdr* section = &section_headers[i];
        const char* name = x86StringInTable(section_names, shstrtab->sh_size, section->sh_name);
        if (name == NULL) {
            continue;
        }

        if (!strcmp(name, ".symtab")) {
            symbol_table_offset = section->sh_offset;
            symbol_table_length = section->sh_size;
        } else if (!strcmp(name, ".strtab")) {
            string_table_offset = section->sh_offset;
            string_table_length = section->sh_size;
        }
    }

    if (symbol_table_offset == 0 || string_table_offset == 0 || (symbol_table_offset & 3) != 0
            || symbol_table_length == 0 || string_table_length == 0
            || (uint64_t) symbol_table_offset + symbol_table_length > size
            || (uint64_t) string_table_offset + string_table_length > size) {
        return ENOEXEC;
    }

    struct Elf32_Sym* symbol_table = (struct Elf32_Sym*) (mem + symbol_table_offset);
    const char* string_table = (const char*) (mem + string_table_offset);
    size_t symbol_count = symbol_table_length / sizeof(struct Elf32_Sym);

    /*
     * Pass 1: count the visible symbols. The array has to be sized up front. 
     * (The second pass re-reads the table; those pages are already
     * resident, or just get demand-loaded again if they were discarded.)
     */
    int total_syms = 0;
    for (size_t i = 0; i < symbol_count; ++i) {
        if (x86IsVisibleSymbol(&symbol_table[i], string_table, string_table_length)) {
            ++total_syms;
        }
    }

    if (total_syms == 0) {
        *out_symbols = NULL;
        *out_count = 0;
        return 0;
    }
    struct module_sym_entry* syms = AllocHeap(total_syms * sizeof(struct module_sym_entry));
    if (syms == NULL) {
        return ENOMEM;
    }

    /*
     * Pass 2: register them. The index is the slot in the array, i.e. the Nth
     * *visible* symbol, not the position in the ELF symbol table.
     *
     * The atoms copy the name (or just hash it), because the mapping holding 
     * 'string_table' is released by our caller. The addresses are as they are in 
     * the file: the instance that is made from the module adds where it is.
     */
    int next = 0;
    for (size_t i = 0; i < symbol_count; ++i) {
        const struct Elf32_Sym* symbol = &symbol_table[i];
        if (!x86IsVisibleSymbol(symbol, string_table, string_table_length)) {
            continue;
        }
        const char* name = string_table + symbol->st_name;     /* checked by x86IsVisibleSymbol() */
        modsymatom_t atom = use_hash ? KeRefModuleSymbolNameAtomHashed(KeHashModuleSymbolName(name))
                                     : KeRefModuleSymbolNameAtom(name);
        if (atom == MODSYMATOM_NONE) {
            for (int j = 0; j < next; ++j) {
                KeDerefModuleSymbolNameAtom(syms[j].sym_name);
            }
            FreeHeap(syms);
            return ENOMEM;
        }
        syms[next].sym_name = atom;
        syms[next].address = symbol->st_value;
        ++next;
    }
    assert(next == total_syms);

    *out_symbols = syms;
    *out_count = total_syms;
    return 0;
}

int ArchLoadSymbols(struct file* file, struct cpz_image* cpz, bool use_hash, struct module_sym_entry** out_symbols, int* out_count) {
    size_t size = cpz != NULL ? KeGetCpzImageSize(cpz) : (size_t) file->node->stat.st_size;

    if (size < sizeof(struct Elf32_Ehdr)) {
        return ENOEXEC;
    }

    /*
     * Read-only, kernel-only (flags == 0), demand-loaded from 'file' (decompressed, if 'cpz') by the
     * page fault handler as we touch it. Not relocated.
     */
    void* map = cpz != NULL ? KeAllocCompressedFileMemory(cpz, 0, size, 0) : KeAllocFileMemory(file, 0, size, 0, 0);
    if (map == NULL) {
        return ENOMEM;
    }

    int res = x86ReadSymbolsFromMapping((size_t) map, size, use_hash, out_symbols, out_count);
    KeFreeMemory(map, size);
    return res;
}
