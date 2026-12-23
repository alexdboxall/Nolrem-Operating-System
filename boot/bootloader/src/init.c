#include <bootloader.h>
#include <elf.h>
#include <util.h>
#include <video.h>

#define ENTRY_POINT __attribute__((__section__(".entrypoint")))

struct kernel_boot_info kboot_info;

/*
 * Whether the display is NOT switched to a framebuffer mode, which it is if the firmware has any. The boot options
 * can turn that off. (It is this way round so that it is zero, and so is in the bss, not the data: the data would
 * push the bss, and the boot information with it, away from 0xA000.)
 */
static bool no_framebuffer;

struct firmware_info* firmware;
struct firmware_info* GetFw(void) {
    return firmware;
}

void* xmemset(void* addr, int c, size_t n)
{
    return __builtin_memset(addr, c, n);
}

void* xmemcpy(void* restrict dst, const void* restrict src, size_t n)
{
    return __builtin_memcpy(dst, src, n);
}

static void HideBootOptionsMessage(void) {
    for (int i = 0; i < 40; ++i) {
        Putchar(2 + i, 23, ' ', BOOTCOL_ALL_BLACK);
    }
}

static void DrawBootMessage() {
    static int dot_cycle = 0;
    for (int j = 0; j < 3; ++j) {
        Putchar(16 + j, 1, (dot_cycle & 3) > j ? '.' : 0, BOOTCOL_WHITE_ON_BLACK);
    }
    ++dot_cycle;
}

static void DisplayBootingHeader(void) {
    Clear();
    SetCursor(2, 1);
    Puts("Booting kernel", BOOTCOL_WHITE_ON_BLACK);
}

static void ShowRamTable(void) {
    Printf("  The RAM table has %d entries:\n  ", GetFw()->num_ram_table_entries);
    for (size_t i = 0; i < GetFw()->num_ram_table_entries; ++i) {
        struct boot_memory_entry ram = GetFw()->ram_table[i];
        int type = BOOTRAM_GET_TYPE(ram.info);

        Printf("      [%s]: 0x%X -> 0x%X (len: 0x%X)\n  ", 
            type == BOOTRAM_TYPE_AVAILABLE ? "AVAIL" :
            (type == BOOTRAM_TYPE_RECLAIMABLE ? "ACPI " : "RESV "),
            (size_t) ram.address,
            (size_t) (ram.address + ram.length - 1),
            (size_t) ram.length
        ); 
    }
}

static void BootOptionsMenu(void) {
    /* Only worth mentioning if there is a choice. */
    bool has_framebuffer_modes = BootHasFramebufferModes();

    const char* options[] = {
        "[1] - Continue booting",
        "[2] - Reboot",
        "",
        "[R] - Show RAM table",        
        NULL
    };

    while (true) {
        Clear();
        SetCursor(2, 1);
        Puts("Boot Options", BOOTCOL_WHITE_ON_BLACK);
        SetCursor(2, 3);
        Puts("Please select an option by pressing that key on your keyboard.", BOOTCOL_GREY_ON_BLACK);

        int i = 0;
        while (options[i] != NULL) {
            SetCursor(4, 5 + i); 
            Puts(options[i], BOOTCOL_GREY_ON_BLACK);
            ++i;
        }
        SetCursor(4, 5 + i);
        if (kboot_info.enable_floppy) {
            Puts("[F] - Disable floppy drive", BOOTCOL_GREY_ON_BLACK);
        } else {
            Puts("[F] - Enable floppy drive", BOOTCOL_GREY_ON_BLACK);
        }
        if (has_framebuffer_modes) {
            SetCursor(4, 5 + i + 1);
            if (!no_framebuffer) {
                Puts("[V] - Use VGA compatibility mode for graphics", BOOTCOL_GREY_ON_BLACK);
            } else {
                Puts("[V] - Use a VESA mode for graphics", BOOTCOL_GREY_ON_BLACK);
            }
        }
        SetCursor(2, 5 + i + 3);
        Printf("Boot structure is at 0x%X, 0x%X", (size_t) &kboot_info, (size_t) kboot_info.ram_table);

retry:;
        char key = WaitKey();
        if (key == '1') {
            break;
        } else if (key == '2') {
            Reboot();
        } else if (key == 'R' || key == 'r') {
            Clear();
            SetCursor(2, 1);
            Puts("RAM Table\n\n", BOOTCOL_WHITE_ON_BLACK);
            ShowRamTable();
            Puts("\n  Press the ESC key to continue.", BOOTCOL_WHITE_ON_BLACK);
            while (CheckKey() != BOOTKEY_ESCAPE) {
                ;
            }
        } else if (key == 'F' || key == 'f') {
            kboot_info.enable_floppy ^= 1;
        } else if ((key == 'V' || key == 'v') && has_framebuffer_modes) {
            no_framebuffer = !no_framebuffer;
        } else {
            goto retry;
        }
    }

    DisplayBootingHeader();
    Puts("...", BOOTCOL_WHITE_ON_BLACK);
}

static bool DisplayBootScreen(void) {
    DisplayBootingHeader();
    SetCursor(2, 23);
    Puts("Press the ESC key to load boot options", BOOTCOL_GREY_ON_BLACK);

    for (int i = 0; i < 4; ++i) {
        DrawBootMessage();
        Sleep(200);
        if (CheckKey() == BOOTKEY_ESCAPE) {
            HideBootOptionsMessage();
            return true;
        }
    }
    HideBootOptionsMessage();
    return false;
}

/*
 * The kernel file is read in at 0x50000, and then each piece is copied to where it goes (which is lower down, from 0x10000),
 * and the bss after it is cleared. A kernel with enough in it (the debug one, with the tests) reaches up to 0x50000 as it is
 * cleared, and so it clears the file's own header, where the entry point and the list of pieces are. So everything that
 * is wanted from the header is taken from it first.
 */
#define MAX_PROGRAM_HEADERS     8

static size_t LoadProgramHeaders(size_t base) {
	struct Elf32_Ehdr* elf = (struct Elf32_Ehdr*) base;
	struct Elf32_Phdr progHeaders[MAX_PROGRAM_HEADERS];
	size_t entry = elf->e_entry;
	uint16_t count = elf->e_phnum;

	if (count > MAX_PROGRAM_HEADERS) {
		Fail("the kernel has too many program headers", NULL);
	}
	xmemcpy(progHeaders, (void*) (base + elf->e_phoff), count * sizeof(struct Elf32_Phdr));

	for (uint16_t i = 0; i < count; ++i) {
		size_t addr = progHeaders[i].p_vaddr;
		size_t fileOffset = progHeaders[i].p_offset;
		size_t size = progHeaders[i].p_filesz;

		if (progHeaders[i].p_type == PHT_LOAD) {
			void* filePos = (void*) (base + fileOffset);

			uint32_t additionalNullBytes = progHeaders[i].p_memsz - progHeaders[i].p_filesz;

            DiagnosticPrintf("Loading here: 0x%X - 0x%X \n  ", addr & 0xFFFFFFF, (addr & 0xFFFFFFF) + size);
			xmemcpy((void*) (size_t) (addr & 0xFFFFFFF), filePos, size);
            
            if (additionalNullBytes > 0) {
                DiagnosticPrintf("BSS here: 0x%X - 0x%X \n  ", (addr & 0xFFFFFFF) + size, (addr & 0xFFFFFFF) + size + additionalNullBytes);
			    xmemset((void*)(size_t)((addr & 0xFFFFFFF) + size), 0, additionalNullBytes);
            }
		}
	}

    return entry;
}

void ENTRY_POINT InitBootloader(struct firmware_info* fw) {
    firmware = fw;

    bool show_boot_options = DisplayBootScreen();
    
    SetCursor(2, 3);
    DiagnosticPrintf("The kernel file is: %s\n  ", fw->kernel_filename);

    if (!DoesFileExist(fw->kernel_filename)) {
        Printf("The kernel file doesn't exist!\n  ");
        while (true) {;}
    }
    
    size_t file_size = GetFileSize(fw->kernel_filename);
    DiagnosticPrintf("The kernel file exists, and has a size of %d KiB\n  ", file_size / 1024);

    LoadFile(fw->kernel_filename, 0x50000);
    DiagnosticPrintf("The kernel image has been loaded into RAM.\n  ");

    size_t entry_point = LoadProgramHeaders(0x50000);
    DiagnosticPrintf("The kernel entry point is at 0x%X\n  ", entry_point);

    kboot_info.enable_floppy = 1;
    kboot_info.num_ram_table_entries = fw->num_ram_table_entries;
    kboot_info.ram_table = fw->ram_table;

    if (show_boot_options) {
        DiagnosticPrintf("Press 9 key to continue...\n");
        while (WaitKey() != '9') {
            ;
        }
        BootOptionsMenu();
    }

    /* Last, as there is no text screen to write to after this. */
    BootChooseGraphics(&kboot_info, !no_framebuffer);

    ExitBootServices();

    ((void(*)(struct kernel_boot_info*)) entry_point)(&kboot_info);
}
