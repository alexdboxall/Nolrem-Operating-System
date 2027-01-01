/*
 * Tests for loading programs and libraries into user address spaces (see 'Usermode' in module.h).
 *
 * There is no switching to a user address space yet, so nothing here runs the code: it looks at what is mapped (by
 * going to the address spaces' pages), and at what a page of a library comes to once it has been relocated (by doing the
 * relocation of a page into a frame of its own, which is what the page fault does).
 *
 * It needs TESTLIB.SYS and TESTAPP.EXE in drv0:/SYSTEM/, and the window manager loaded (TESTLIB uses it).
 */

#include <_test.h>
#include <common.h>
#include <vmm.h>
#include <module.h>
#include <phys.h>
#include <arch.h>
#include <errno.h>
#include <string.h>

#define LIB_PATH    "drv0:/SYSTEM/TESTLIB.SYS"
#define APP_PATH    "drv0:/SYSTEM/TESTAPP.EXE"

static struct virt_page* PageOf(struct vas* vas, size_t virt) {
    KeLockVas(vas);
    struct virt_page* vp = KeGetVirtualPageFromVirt(vas, virt);
    KeUnlockVas(vas);
    return vp;
}

static size_t AddressOf(struct module_instance* inst, const char* name) {
    return KeResolveSymbol(inst, name);
}

static bool InAliasArea(size_t addr) {
    return addr >= ARCH_USER_KALIAS_BASE && addr < ARCH_USER_KALIAS_LIMIT;
}

/* The first segment of the module that has all of `want` and none of `unwanted`. */
static int FindSegment(const struct module* mod, int want, int unwanted) {
    for (int i = 0; i < mod->num_segments; ++i) {
        if ((mod->segments[i].flags & want) == want && !(mod->segments[i].flags & unwanted)) {
            return i;
        }
    }
    return -1;
}

/*
 * What the page of `inst` that holds `addr` (an address in it, in the segment `seg`, which is one that isn't written to) is once
 * it is read in and relocated, and the word of it at `addr`.
 */
static uint32_t RelocatedWordAt(struct module_instance* inst, int seg, size_t addr) {
    const struct module_segment* s = &inst->mod->segments[seg];
    size_t first = (s->vaddr & ~((size_t) PAGE_SIZE - 1));
    size_t page = (addr - inst->reloc_base - first) / PAGE_SIZE;
    struct page_origin* po = inst->seg_origins[seg][page];
    CHECK(po != NULL && po->is_file);

    size_t frame = KeAllocPhys();
    CHECK(frame != 0);
    CHECK(KeRelocatableReload(frame, &po->loader, po) == 0);
    uint8_t* mem = VmmMapFrame(frame);
    CHECK(mem != NULL);
    uint32_t word;
    memcpy(&word, mem + (addr - inst->reloc_base) % PAGE_SIZE, sizeof(word));
    VmmUnmapFrame(mem);
    KeDerefPhys(frame);
    return word;
}

/* The address of the first relocation of `inst` that is of the symbol called `name`, as linked (an offset from `reloc_base`), or 0. */
static size_t FirstRelocationOf(struct module_instance* inst, const char* name) {
    struct module* mod = inst->mod;
    modsymatom_t atom = KeFindModuleSymbolNameAtom(name);
    CHECK(atom != MODSYMATOM_NONE);
    for (int i = 0; i < mod->num_relocs; ++i) {
        const struct module_fixup* fx = &mod->fixups[mod->relocs[i].fixup];
        if (!(fx->flags & MODRELOC_IMPORT) || fx->value != atom) {
            continue;
        }
        /* page_relocs says which page each is on: find the one that this is */
        for (size_t pg = 0; pg < mod->image_size / PAGE_SIZE; ++pg) {
            if ((uint32_t) i >= mod->page_relocs[pg] && (uint32_t) i < mod->page_relocs[pg + 1]) {
                return pg * PAGE_SIZE + mod->relocs[i].page_offset;
            }
        }
    }
    return 0;
}

static void TestLibrary(void) {
    struct vas* a = KeCreateVas();
    struct vas* b = KeCreateVas();
    CHECK(a != NULL && b != NULL);

    struct module_instance* ia;
    struct module_instance* ib;
    CHECK(KeOpenModule(a, LIB_PATH, MODVER_ANY, 0, 0, &ia) == 0);
    CHECK(ia->user && ia->mod->user_image && !ia->mod->fixed);
    CHECK(ia->reloc_base >= ARCH_USER_AREA_BASE && ia->reloc_base + ia->mod->image_size <= ARCH_USER_KALIAS_BASE);
    CHECK((ia->reloc_base & (PAGE_SIZE - 1)) == 0);

    /* A second address space gets the very same instance, at the same address. */
    CHECK(KeOpenModule(b, LIB_PATH, MODVER_ANY, 0, 0, &ib) == 0);
    CHECK(ib == ia);

    /* Its code is the same pages in both (one origin, loaded and relocated once), and its data is each one's own. */
    int text = FindSegment(ia->mod, MODSEG_EXEC, 0);
    int data = FindSegment(ia->mod, MODSEG_WRITE, 0);
    CHECK(text >= 0 && data >= 0);
    size_t text_addr = ia->reloc_base + (ia->mod->segments[text].vaddr & ~((size_t) PAGE_SIZE - 1));
    size_t data_addr = ia->reloc_base + (ia->mod->segments[data].vaddr & ~((size_t) PAGE_SIZE - 1));
    struct virt_page* ta = PageOf(a, text_addr);
    struct virt_page* tb = PageOf(b, text_addr);
    struct virt_page* da = PageOf(a, data_addr);
    struct virt_page* db = PageOf(b, data_addr);
    CHECK(ta != NULL && tb != NULL && da != NULL && db != NULL);
    CHECK(ta != tb && da != db);
    CHECK(ta->user && ta->executable && !ta->write);
    CHECK(da->user && da->write && !da->executable);
    if (!ta->present && !tb->present) {
        CHECK(ta->origin == tb->origin);
    }
    if (!da->present && !db->present) {
        CHECK(da->origin != db->origin);
    }

    /*
     * What it imports is where usermode sees it: one function of the kernel, one of the window manager, both in the alias area, and
     * the same in every address space. The page they are in is a user page that can be run and not written to.
     */
    size_t utf8 = AddressOf(ia, "EncodeUtf8");
    size_t desktop = AddressOf(ia, "GetDesktopWindow");
    CHECK(utf8 != 0 && desktop != 0);
    CHECK(InAliasArea(utf8) && InAliasArea(desktop));
    CHECK((utf8 & ~((size_t) PAGE_SIZE - 1)) != (desktop & ~((size_t) PAGE_SIZE - 1)));
    for (int which = 0; which < 2; ++which) {
        struct virt_page* vp = PageOf(which == 0 ? a : b, utf8);
        CHECK(vp != NULL && vp->user && vp->executable && !vp->write);
        vp = PageOf(which == 0 ? a : b, desktop);
        CHECK(vp != NULL && vp->user && vp->executable && !vp->write);
    }

    /* What isn't 'userexec' isn't there for usermode, whether the kernel exports it or not. */
    CHECK(AddressOf(ia, "KeAllocAnonMemory") == 0);
    CHECK(AddressOf(ia, "KePanic") == 0);
    CHECK(AddressOf(ia, "WmCreateApp") == 0);

    /* And the relocation of the call to it, once the page is read in, is a call to that: the addend that was in the file, from there. */
    size_t call_offset = FirstRelocationOf(ia, "EncodeUtf8");
    CHECK(call_offset != 0);
    uint32_t word = RelocatedWordAt(ia, text, ia->reloc_base + call_offset);
    CHECK((uint32_t) (word + ia->reloc_base + call_offset + 4) == (uint32_t) utf8);

    /* Its own symbols are where it is. */
    CHECK(AddressOf(ia, "TestLibCounter") >= data_addr && AddressOf(ia, "TestLibCounter") < ia->reloc_base + ia->mod->image_size);

    /* Where it already is, in an address space, is taken: that one gets another instance, somewhere else. */
    struct vas* c = KeCreateVas();
    CHECK(c != NULL);
    CHECK(KeAllocParticularVirtRange(c->va, ia->reloc_base, ia->mod->image_size) == 0);
    struct module_instance* ic;
    CHECK(KeOpenModule(c, LIB_PATH, MODVER_ANY, 0, 0, &ic) == 0);
    CHECK(ic != ia && ic->reloc_base != ia->reloc_base);
    /* ...and what it imports is the same as for the first, as there is one of the kernel. */
    CHECK(AddressOf(ic, "EncodeUtf8") == utf8);
    KeCloseModule(c, ic);
    KeFreeVirtEx(c->va, ia->reloc_base, ia->mod->image_size);

    /* It can't be opened in the kernel's address space: it isn't a driver. */
    struct module_instance* bad;
    CHECK(KeOpenModule(KeGetKernelVas(), LIB_PATH, MODVER_ANY, 0, 0, &bad) == ENOEXEC);

    /* Closing it gives everything back: the pages are gone, and so is the range. */
    size_t base = ia->reloc_base;
    size_t image = ia->mod->image_size;
    KeCloseModule(a, ia);
    CHECK(PageOf(a, text_addr) == NULL && PageOf(a, utf8) == NULL && PageOf(a, desktop) == NULL);
    CHECK(PageOf(b, text_addr) != NULL && PageOf(b, utf8) != NULL);       /* still in use by the other */
    CHECK(KeAllocParticularVirtRange(a->va, base, image) == 0);
    KeFreeVirtEx(a->va, base, image);
    KeCloseModule(b, ib);
    CHECK(PageOf(b, text_addr) == NULL && PageOf(b, utf8) == NULL);

    KeDerefObject(a);
    KeDerefObject(b);
    KeDerefObject(c);
}

static void TestProgram(void) {
    struct vas* a = KeCreateVas();
    struct vas* b = KeCreateVas();
    CHECK(a != NULL && b != NULL);

    /*
     * TESTLIB isn't loaded when it is (nothing has opened it since it was last closed, and the module is only found by name when it is
     * in the list), so this is what finds it where libraries are.
     */
    struct module_instance* app;
    size_t entry = 0;
    CHECK(KeLoadUserProgram(a, APP_PATH, &app, &entry) == 0);
    CHECK(app->user && app->mod->fixed && app->reloc_base == 0);
    CHECK(app->mod->image_start == ARCH_USER_APP_BASE);
    CHECK(entry >= ARCH_USER_APP_BASE && entry < app->mod->image_size);
    CHECK(entry == AddressOf(app, "TestAppStart"));

    int text = FindSegment(app->mod, MODSEG_EXEC, 0);
    int data = FindSegment(app->mod, MODSEG_WRITE, 0);
    CHECK(text >= 0 && data >= 0);
    CHECK(app->mod->segments[text].vaddr == ARCH_USER_APP_BASE);
    struct virt_page* vp = PageOf(a, ARCH_USER_APP_BASE);
    CHECK(vp != NULL && vp->user && vp->executable && !vp->write);
    vp = PageOf(a, app->mod->segments[data].vaddr & ~((size_t) PAGE_SIZE - 1));
    CHECK(vp != NULL && vp->user && vp->write && !vp->executable);
    CHECK(PageOf(a, ARCH_USER_APP_BASE - PAGE_SIZE) == NULL);            /* nothing below it */

    /* The library it needs is there, and what the program calls in it is the library's. */
    CHECK(app->mod->num_dependencies == 2);                              /* TESTLIB and the kernel */
    struct module_instance* lib = NULL;
    for (int i = 0; i < app->mod->num_dependencies; ++i) {
        if (!app->open_deps[i]->mod->builtin) {
            lib = app->open_deps[i];
        }
    }
    CHECK(lib != NULL && lib->user && !lib->mod->fixed);
    CHECK(KeResolveSymbol(lib, "TestLibCallKernel") != 0);
    size_t call = FirstRelocationOf(app, "TestLibCallKernel");
    CHECK(call != 0);
    uint32_t word = RelocatedWordAt(app, text, call);
    CHECK((uint32_t) (word + call + 4) == (uint32_t) KeResolveSymbol(lib, "TestLibCallKernel"));
    CHECK(KeResolveSymbol(app, "EncodeUtf8") != 0 && InAliasArea(KeResolveSymbol(app, "EncodeUtf8")));

    /* Another address space running the same program gets the same instance, where it is. */
    struct module_instance* app_b;
    size_t entry_b = 0;
    CHECK(KeLoadUserProgram(b, APP_PATH, &app_b, &entry_b) == 0);
    CHECK(app_b == app && entry_b == entry);
    CHECK(app->open_deps[0] == app_b->open_deps[0]);

    /* The same address space can't have a second program at the same place, but can have the same one again. */
    struct module_instance* again;
    size_t entry_again = 0;
    CHECK(KeLoadUserProgram(a, APP_PATH, &again, &entry_again) == 0);
    CHECK(again == app);
    KeCloseModule(a, again);

    /* A library isn't a program, and a program isn't for the kernel. */
    struct module_instance* wrong;
    size_t wrong_entry;
    CHECK(KeLoadUserProgram(a, LIB_PATH, &wrong, &wrong_entry) == ENOEXEC);
    CHECK(KeOpenModule(KeGetKernelVas(), APP_PATH, MODVER_ANY, 0, 0, &wrong) == ENOEXEC);

    KeCloseModule(a, app);
    CHECK(PageOf(a, ARCH_USER_APP_BASE) == NULL);
    CHECK(PageOf(b, ARCH_USER_APP_BASE) != NULL);
    KeCloseModule(b, app_b);
    CHECK(PageOf(b, ARCH_USER_APP_BASE) == NULL);
    KeDerefObject(a);
    KeDerefObject(b);
}

test_export void RunUserModuleTests(void) {
    RUN_TEST(TestProgram);          /* first, as it is what needs TESTLIB to be found by name */
    RUN_TEST(TestLibrary);
    KeLogPrintf("user module tests: ALL PASSED\n");
}
