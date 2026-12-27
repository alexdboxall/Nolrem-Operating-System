#pragma once

#include <common.h>
#include <spinlock.h>
#include <obj.h>

struct file;
struct cpz_image;
struct vas;
struct page_origin;
struct virt_loader;

/*
 * Modules (dynamic libraries and drivers).
 *
 * A `struct module` is what is in the file: its name and version, what it depends on, what it exports and what
 * has to be relocated when it is moved. It doesn't depend on where it is loaded, and there is only one of it per file.
 *
 * A `struct module_instance` is that module relocated to a particular address (`reloc_base`), along with the
 * instances of the modules it depends on that it was linked against. It is what is used (it is what usermode holds
 * for a dynamic library). A module can have several instances, at different addresses, because the address that
 * one process loaded it at might already be taken in another. But an instance isn't tied to one address space: if
 * the address range it is at is free in the address space that is opening the module (and the same goes for the 
 * instances it depends on), then that same instance is shared, rather than relocating another copy.
 *
 * So the address space a module is opened in (KeOpenModule) records the range the instance takes up there, and
 * KeCloseModule gives it back.
 *
 * Which instances can be shared is kept in a list on the module. An instance is on it for as long as it is 
 * being used (has an address space that it is open in), and the list holds a reference to it for that time, so 
 * anything found on the list is safe to take a reference to. When the last KeCloseModule() takes it off, the 
 * instance is unloaded as soon as whoever else has a reference to it lets go.
 *
 * The modules themselves are kept (they are only what is in a file) so they don't have to be read again.
 */

#define MODVER_ANY                             0   // e.g. "1.0" allowed for request "3.5"
#define MODVER_THIS_OR_HIGHER                  1   // e.g. "4.x", "3.6", etc. allowed for request "3.5"
#define MODVER_EXACT_MAJOR_OR_HIGHER_MINOR     2   // e.g. "3.7" allowed for request "3.5" (but not "4.0")
#define MODVER_EXACT                           3   // e.g. "3.5" for request "3.5"

/*
 * Symbol names are interned: a name is stored once, and a module's symbol and relocation tables hold a small 
 * number that refers to it, so the same name in lots of tables (e.g. everything that imports `KePanic`) isn't 
 * a string compared and kept lots of times. Each reference to an atom must be released with 
 * KeDerefModuleSymbolNameAtom().
 *
 * The kernel's own symbols are only known by their hash (so the kernel doesn't carry all its names around). An 
 * atom made from a hash and one made from a name that hashes the same are one and the same atom. 
 */
typedef uint32_t modsymatom_t;
#define MODSYMATOM_NONE     0       /* never a real atom: what the functions give on failure */

/* Returns MODSYMATOM_NONE if there is no memory. */
modsymatom_t KeRefModuleSymbolNameAtom(const char* name);
modsymatom_t KeRefModuleSymbolNameAtomHashed(uint64_t hash);
void KeDerefModuleSymbolNameAtom(modsymatom_t atom);

/* The atom for a name if there is one (i.e. if any module has something by that name), without taking a reference. */
modsymatom_t KeFindModuleSymbolNameAtom(const char* name);

/* What KeRefModuleSymbolNameAtomHashed() wants, for a name. 63 bits. */
uint64_t KeHashModuleSymbolName(const char* name);

struct module_deps {
    char* name;                 // strdup'd
    int ver_mode;               // MODVER_...
    uint16_t major_ver;
    uint16_t minor_ver;
};

struct module_sym_entry {
    modsymatom_t sym_name;
    size_t address;             // as linked: add the instance's `reloc_base` to get the address in use
};

/*
 * What the symbol of a relocation is. The value that it gets in the end is called S below.
 */
#define MODRELOC_IMPORT     1   // `sym_name` is a symbol from the module's dependencies: S is where that is
#define MODRELOC_LOCAL      2   // defined by this module, at `sym_value`: S is `reloc_base` + `sym_value`
#define MODRELOC_ABSOLUTE   4   // S is `sym_value`
#define MODRELOC_WEAK       8   // an import that is allowed to not be there, in which case S is 0
                                // (with none of these, there is no symbol, and S is 0)

/*
 * One relocation, in full. It is what KeApplyRelocation() takes, and is not how a module keeps them (there are a
 * lot of them, and they are very much alike): see `module_fixup` and `module_reloc`.
 */
struct module_reloc_entry {
    modsymatom_t sym_name;      // for MODRELOC_IMPORT
    size_t offset;              // from the start of the module (so from `reloc_base`) to what is to be patched
    uint8_t mode;               // how S is used: architecture specific (see ArchComputeRelocation())
    uint8_t flags;              // MODRELOC_...
    size_t sym_value;           // for MODRELOC_LOCAL and MODRELOC_ABSOLUTE
};

/*
 * What a module keeps for its relocations. Most of them are one of a few dozen sorts (a call to the same function of
 * the kernel from all over the module, or `B + A` for every pointer in a table), so what is the same about them is
 * kept once, in a `module_fixup`, and each relocation is only where it is and which of those it is:
 *
 *   `fixups`     one for each different (mode, flags, value). At most MODULE_MAX_FIXUPS.
 *   `relocs`     4 bytes each. In the order of where they are, so by page of the image and then by `page_offset`.
 *   `page_relocs` for each page of the image, the first of `relocs` that starts on it, and (at the end) `num_relocs`.
 *                So the relocations of a page are found without a search, which is what the page loader wants.
 *
 * An instance has one S for each fixup (`fixup_values`), rather than one for each relocation.
 */
#define MODULE_MAX_FIXUPS   0xFFFF

struct module_fixup {
    size_t value;               // for MODRELOC_IMPORT the atom of the symbol, else `sym_value` of MODRELOC_LOCAL and MODRELOC_ABSOLUTE
    uint8_t mode;               // how S is used: architecture specific (see ArchComputeRelocation())
    uint8_t flags;              // MODRELOC_...
};

struct module_reloc {
    uint16_t page_offset;       // from the start of the page of the image that it starts on
    uint16_t fixup;             // index in `fixups`
};

/*
 * How ArchLoadModuleInfo() makes them: KeRelocBuilderInit(), then KeRelocBuilderAdd() for each (in any order), and
 * then KeRelocBuilderFinish() to put them in the module, or KeRelocBuilderAbort() to give up. Nothing is changed in the
 * module until Finish(). `image_size` is of the module, which is where they have to be.
 */
struct module_reloc_builder {
    struct module_reloc_raw* raw;
    int count;
    int capacity;
    struct module_fixup* fixups;
    int num_fixups;
    int fixups_capacity;
    int last_fixup;                 // the one that was used last
    size_t image_size;
};

struct module;

void KeRelocBuilderInit(struct module_reloc_builder* b, size_t image_size);

/* Makes room for `count` relocations (all that will be added). ENOMEM. */
int KeRelocBuilderReserve(struct module_reloc_builder* b, int count);

/*
 * Adds one. For MODRELOC_IMPORT `value` is the atom of the symbol, which this takes the caller's reference on (also
 * when it fails). Returns 0, ENOMEM, or ENOEXEC (too many different ones, or not in the image, or no room reserved).
 */
int KeRelocBuilderAdd(struct module_reloc_builder* b, size_t offset, uint8_t mode, uint8_t flags, size_t value);

/* Puts them in `mod` (`relocs`, `num_relocs`, `fixups`, ...). On failure the builder is given up, and `mod` is as it was. */
int KeRelocBuilderFinish(struct module_reloc_builder* b, struct module* mod);
void KeRelocBuilderAbort(struct module_reloc_builder* b);

/*
 * A part of the module that is loaded into memory. Starts at `vaddr` from the start of the module (which doesn't
 * have to be the start of a page, but is the same distance into one as `file_offset` is). The first `file_size` 
 * bytes are from the file (from `file_offset`), and the rest up to `mem_size` is zeroes, as is anything else in the 
 * pages it is in. Segments don't share any pages.
 */
#define MODSEG_READ     1
#define MODSEG_WRITE    2
#define MODSEG_EXEC     4
#define MODSEG_PAGEABLE 8       /* may be paged out. Without it, a segment in the kernel's address space is read in and
                                   pinned when the module is opened (so it can be used where a page fault can't be served) */
#define MODSEG_USEREXEC 16      /* of a kernel module: what usermode may run (see 'Usermode' below) */
#define MODSEG_USERIMAGE 32     /* the module is made for usermode */

struct module_segment {
    size_t vaddr;
    size_t file_offset;
    size_t file_size;
    size_t mem_size;
    uint8_t flags;
};

struct module {
    struct obj_header hdr;
    char* path;
    char* module_name;          // strdup'd
    uint16_t major_ver;
    uint16_t minor_ver;
    int num_dependencies;
    int num_symbols;
    int num_relocs;
    int num_fixups;
    struct module_deps* dependencies;
    struct module_sym_entry* symbols;       // sorted by `sym_name`
    struct module_fixup* fixups;            // see module_fixup
    struct module_reloc* relocs;            // in the order of where they are (each is within a segment)
    uint32_t* page_relocs;                  // the first of `relocs` on each page of the image, and `num_relocs`: one more
                                            // than there are pages. NULL if there are no relocations.
    int num_segments;
    struct module_segment* segments;        // sorted by `vaddr`

    size_t image_size;          // the address space an instance takes up, whole pages (from 0, so for a `fixed` one that is up to its end)
    size_t image_start;         // where the first page of the image is: 0, except for a `fixed` module
    size_t entry;               // where it starts, as linked (add `reloc_base`)
    bool fixed;                 // a program: linked to be at `image_start`, and always loaded there (so its `reloc_base` is 0)
    bool user_image;            // made for usermode (a program or a library). It can only be opened in a user address space.
    struct file* file;          // what the pages of an instance are loaded (and relocated) from
    struct cpz_image* cpz;      // if that is CPZ compressed (see cpz.h): the image of it, and every file offset in
                                // `segments` is in the decompressed image. NULL for a plain file. Held for the module's life.
    bool builtin;               // the kernel: it is where it is, and there is only one instance of it

    /* 
     * Where the 'indirect' functions of the module start (see common.h), as linked, which is in the terms of 
     * `segments`. They are read from the file, and pages of the module are put through ArchPatchIndirectEntries() with
     * them as they are loaded. NULL if there are none.
     */
    size_t* indirect_entries;
    int num_indirect_entries;

    /* Both protected by the module lock. */
    struct module* next;
    struct module_instance* instances;
};

/* Where a module_instance is taking up address space. Protected by the module lock. */
struct module_instance_use {
    struct vas* vas;            // not a reference: KeCloseModule() must be called before the address space goes
    int count;                  // opens (and opens of things that depend on it) in that address space
    struct module_instance_use* next;
};

/*
 * Where usermode sees the 'userexec' pages of an instance that is in the kernel's address space (the kernel, or a driver).
 * See 'Usermode' above KeOpenModule().
 */
#define MODULE_MAX_ALIASES  2

struct module_alias {
    size_t kernel_addr;                     // where the pages are in the kernel's address space
    size_t pages;
    size_t user_addr;                       // and where every user address space that uses the instance has them
    struct page_origin** origins;           // of the frames that are the same ones
    bool owns_origins;                      // (as opposed to the instance's own, for a segment of it)
};

struct module_instance {
    struct obj_header hdr;
    struct module* mod;                     // holds a reference
    size_t reloc_base;
    bool user;                              // is in user address spaces, as opposed to the kernel's: its imports are what
                                            // usermode can see (the aliases of the instances that are in the kernel's)
    bool aliases_ready;                     // `aliases` is set (set once, with all of it written first)
    int num_aliases;
    struct module_alias aliases[MODULE_MAX_ALIASES];
    size_t alias_base;                      // all of them are in this range of the user alias area
    size_t alias_bytes;
    struct module_instance** open_deps;     // `mod->num_dependencies` of them, each a reference
    size_t* fixup_values;                   // S for each of `mod->fixups`, worked out when the instance is made
    struct page_origin*** seg_origins;      // for each segment, the pages of it that are the same in every
                                            // address space (those that are read only), or NULL

    /* Protected by the module lock. */
    bool listed;                            // on `mod->instances`, which holds a reference: set while `uses` isn't empty
    bool unload_requested;                  // KeRequestModuleUnload() has been called for it, and holds a reference until it is done
    struct module_instance* next_instance;  // the others of the same module
    struct module_instance_use* uses;
};

/*
 * Usermode.
 *
 * A module is either made for the kernel (a driver) or for usermode (a program or a library, see PF_USERIMAGE in
 * elf.h), and only opens in the address spaces of its own kind.
 *
 *  - A library is relocated like a driver is, to one address that is picked at random the first time it is used, and it is
 *    shared by every address space that has that address free (a different instance, at another address, if one hasn't).
 *    Its code and read only data are the same frames in all of them, and relocated once. The rest (the data and the bss)
 *    is each address space's own.
 *  - A program is linked for ARCH_USER_APP_BASE and goes there, whatever else is in the address space.
 *    (There are no relocations to do for where it is, but it has the ones for what it imports, like anything else.)
 *  - What a program or a library can import from the kernel or from a driver is only what they have marked 'userexec'
 *    (so it is code that is made to run in usermode). The kernel's mapping of those pages is not for usermode (SMEP would
 *    stop the kernel using them if it were), so each user address space has a mapping of its own of the same frames, and
 *    the import is the address in that: the same one in every address space (ARCH_USER_KALIAS_BASE and up). Anything
 *    else of the kernel's, even if it is exported, is not found by usermode.
 *    A driver is a single instance (so its data is, too), which is in the kernel's address space; the instance that a
 *    user address space gets of a driver is that one, with that part of it mapped.
 *  - A dependency (the NEEDS of a module) that isn't loaded yet is looked for in drv0:/SYSTEM/ by its name
 *    (NAME.SYS) when it is for usermode.
 */

/*
 * Opens the module in the file `path`, and gives back an instance of it in `vas` (the kernel's, for a driver). The
 * module has to be a version that matches the request. If it was already open it is that one, and if one of its 
 * instances fits in `vas` it is shared (so the same instance can come back for different address spaces). 
 * 
 * The caller gets a reference on the instance, and must give it back with KeCloseModule() (not just KeDerefObject, 
 * which would leave the address space taken, and the instance on the list of ones that can be shared).
 * 
 * Errors: ENOENT (no such file, or a version of it doesn't match, or a dependency isn't available), ELOOP (the
 * dependencies are circular), ENOMEM, ENOEXEC (not a module).
 */
int KeOpenModule(struct vas* vas, const char* path, int ver_mode, uint16_t major_request, uint16_t minor_request, 
                 struct module_instance** out);

/* The same for a module that has already been opened (by path), which is looked up by name. */
int KeOpenModuleByName(struct vas* vas, const char* name, int ver_mode, uint16_t major_request, uint16_t minor_request, 
                       struct module_instance** out);

/* Undoes KeOpenModule()/KeOpenModuleByName(): gives back the address space and the reference. */
void KeCloseModule(struct vas* vas, struct module_instance* inst);

/*
 * Loads the program in `path` into the user address space `vas` (at ARCH_USER_APP_BASE), along with the libraries it needs,
 * and gives where it starts in `*entry`. Give it back with KeCloseModule(). ENOEXEC if the file is a library or a driver.
 * Doesn't start anything: that is up to whoever makes the process.
 */
int KeLoadUserProgram(struct vas* vas, const char* path, struct module_instance** out, size_t* entry);

/* Where a module's own start is (its entry point, for a program), in the address space it is in. */
size_t KeGetModuleEntry(struct module_instance* inst);

/*
 * For a kernel resident module (one that was opened with KeLoadResidentModule(), and has not been closed) to say that
 * it has failed and wants to go: `addr` is any address in the module (a function of its own will do), and which
 * module it is is found from that. The module can't close itself (it is running, and its code is about to go), and what
 * opened it isn't necessarily watching (that is the point: it is a thread that the module started that failed, long after
 * InitDriver() returned), so it is the system message box's thread that does it: it is sent SYSMSG_UNLOAD_MODULE, and
 * calls KeFinishModuleUnload() for it. That does the KeCloseModule() that the opener of the module would have, so if
 * this has been called, the opener must not do that as well.
 *
 * Returns 0, ENOENT (`addr` is not in a module that is open in the kernel's address space), or EALREADY (it has already
 * been asked). It doesn't wait, and doesn't allocate or take anything that can block: it can be called with the
 * scheduler lock held.
 *
 * Nothing stops the module's code running until the message is dealt with, which can be at any time after this returns
 * (on another CPU, at once). So a thread of the module that calls this has to be one that never returns to the module's
 * code again: it blocks for good, and it does so before it lets go of the scheduler lock that it called this with (the
 * message can't be dealt with until it does), as the module's own AcpicaUnloadAndPark() does. And everything that the
 * module has given to the kernel (an interrupt handler, a timer, the like) must be taken back first. Its threads' stacks
 * are not given back, as there is no terminating them yet.
 */
int KeRequestModuleUnload(const void* addr);

/* What the thread that deals with SYSMSG_UNLOAD_MODULE does for it. */
void KeFinishModuleUnload(struct module_instance* inst);

uint16_t KeGetModuleMajorVersion(struct module_instance* mod);
uint16_t KeGetModuleMinorVersion(struct module_instance* mod);
bool KeIsMatchingModuleVersion(struct module* mod, int ver_mode, uint16_t major, uint16_t minor);

/*
 * Finds a symbol that `user_of_symbol` is able to use: one of its own, or one of the instances it depends on. Gives
 * the address that it is at in that instance (so already relocated), or 0 if there is no such symbol.
 */
size_t KeResolveSymbol(struct module_instance* user_of_symbol, const char* sym_name);
size_t KeResolveSymbolAtom(struct module_instance* user_of_symbol, modsymatom_t sym_name);

/*
 * Patches one place in the instance's image, in memory that is already loaded (so it has to be mapped in the 
 * current address space). It isn't needed to load a module, as the pages are relocated as they are read in, but 
 * is for anything that moves an instance's pages around itself. 
 *
 * Returns ENOENT if the symbol isn't there (and isn't weak), or EINVAL.
 */
int KeApplyRelocation(struct module_instance* mod, struct module_reloc_entry* reloc);

/*
 * The page loader of an instance (a `virt_loader`'s `reload_func`; `context_p` is the instance and `context_s`
 * which of its segments): fills the frame with that page of the segment from the file, and relocates it.
 */
int KeRelocatableReload(size_t frame, struct virt_loader* vr, struct page_origin* po);

/* Copies the name of an atom out, if it has one (the kernel's symbols don't). */
bool KeGetModuleSymbolNameAtomName(modsymatom_t atom, char* out, size_t out_size);

void KeInitModule(void);
void KeInitModuleSymbolAtoms(void);     /* called by KeInitModule() */

/* Makes the kernel (from KERNEL.SYM) a module, which is how everything else finds the kernel's symbols. */
struct module_instance* KeLoadKernelModule(void);
