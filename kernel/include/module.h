#pragma once

#include <common.h>
#include <spinlock.h>

struct module;

#define MODVER_ANY                             0   // e.g. "1.0" allowed for request "3.5"
#define MODVER_THIS_OR_HIGHER                  1   // e.g. "4.x", "3.6", etc. allowed for request "3.5"
#define MODVER_EXACT_MAJOR_OR_HIGHER_MINOR     2   // e.g. "3.7" allowed for request "3.5" (but not "4.0")
#define MODVER_EXACT                           3   // e.g. "3.5" for request "3.5"

/*
struct module_deps {
    const char* name;
    int ver_mode;
    uint16_t major_ver;
    uint16_t minor_ver;
};

typedef uint32_t modsymatom_t;

struct module_sym_entry {
    modsymatom_t sym_name;
    size_t address;
};

struct module_reloc_entry {
    modsymatom_t sym_name;
    size_t offset;
    uint8_t mode;
};

struct module {
    struct obj_header hdr;
    char* module_name;        // strdup'd
    uint16_t major_ver;
    uint16_t minor_ver;
    int num_dependencies;
    int num_symbols;
    int num_relocs;
    struct module_deps* dependencies;
    struct module_sym_entry* symbols;
    struct module_reloc_entry* relocs;
};

struct module_instance {
    struct obj_header hdr;
    struct module* mod;        // holds ref to this too
    size_t reloc_base;
    struct module_instance* open_deps;
};

// creates a new module if not alreadyopen (with same ver). otherwise, references existing one
struct module_instance* KeOpenModule(const char* path, int ver_mode, uint16_t major_request, uint16_t minor_request);
modsymatom_t KeRefModuleSymbolNameAtom(const char* name);
void KeDerefModuleSymbolNameAtom(modsymatom_t index);
uint16_t KeGetModuleMajorVersion(struct module_instance* mod);
uint16_t KeGetModuleMinorVersion(struct module_instance* mod);
static void KeCleanupModule(void* _mod);

size_t KeResolveSymbol(struct module_instance* user_of_symbol, const char* sym_name);
int KeApplyRelocation(struct module_instance* mod, struct module_reloc_entry* reloc);
*/




void KeInitModule(void);

struct module* KeCreateModule(const char* path);
struct module* KeLoadKernelModule(void);

uint16_t KeGetModuleMajorVersion(struct module* mod);
uint16_t KeGetModuleMinorVersion(struct module* mod);

bool KeIsMatchingModuleVersion(struct module* mod, int ver_mode, uint16_t major, uint16_t minor);
size_t KeResolveSymbol(const char* sym, const char* mod_name, int ver_mode, uint16_t major, uint16_t minor);

struct symbol_list;
struct symbol {
    uint64_t hash_or_str;
    size_t addr;
} __attribute__((packed));

struct symbol_list* KeCreateSymbolList(int total_syms);
int KeAddToSymbolList(struct symbol_list* sl, int index, const char* id, bool use_hash, size_t addr);
void KeDestroySymbolList(struct symbol_list* sl);
void KeAddToSymbolListPreHashed(struct symbol_list* sl, int index, uint64_t hash, size_t addr);
struct symbol* KeFindSymbol(struct symbol_list* sl, const char* id);
