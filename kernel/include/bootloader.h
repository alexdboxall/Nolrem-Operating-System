#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define BOOTCOL_ALL_BLACK       0x00
#define BOOTCOL_GREY_ON_BLACK   0x07
#define BOOTCOL_WHITE_ON_BLUE   0x1F
#define BOOTCOL_WHITE_ON_BLACK  0x0F

#define BOOTRAM_TYPE_AVAILABLE      0
#define BOOTRAM_TYPE_RESERVED       1
#define BOOTRAM_TYPE_RECLAIMABLE    2

#define BOOTRAM_GET_TYPE(info) (info & 0xF)
struct boot_memory_entry {
    uint64_t address;
    uint64_t length;
    uint64_t info;
};

#define BOOTKEY_NONE     0

#define BOOTKEY_SPACE    ' '
#define BOOTKEY_UP       1
#define BOOTKEY_DOWN     2
#define BOOTKEY_LEFT     3
#define BOOTKEY_RIGHT    4

#define BOOTKEY_BKSP     0x8
#define BOOTKEY_ESCAPE   0x1B  
#define BOOTKEY_TAB      0x9   // '\t'
#define BOOTKEY_ENTER    0xD   // '\r' 

#define BOOTVIDEO_GET_BPP(info)  (info & 0xFF)
#define BOOTVIDEO_VGA_TEXT(info) ((info >> 8) & 1) 
#define BOOTVIDEO_VGA_16(info)   ((info >> 9) & 1) 
#define BOOTVIDEO_BANKED(info)   ((info >> 10) & 1)

struct boot_video_mode {
    size_t width;
    size_t height;
    size_t pitch;               /* bytes from one line to the next */
    size_t info;                /* BOOTVIDEO_ macros */

    /* Where the colour is in a pixel (direct colour modes). A channel is 'size' bits wide, and its lowest bit is bit 'pos'. */
    uint8_t red_size, red_pos;
    uint8_t green_size, green_pos;
    uint8_t blue_size, blue_pos;
    uint16_t reserved;

    void* framebuffer;          /* physical address of the top left pixel (linear modes) */
    size_t firmware_id;         /* what the firmware calls this mode (the VBE mode number on a PC) */
} __attribute__((packed));

struct boot_video {
    size_t current_mode;        /* index into all_modes */
    size_t total_modes;

    void* framebuffer;          /* the current mode's, copied here for convenience */

    struct boot_video_mode* all_modes;
} __attribute__((packed));

struct firmware_info {
    size_t num_ram_table_entries;
    struct boot_memory_entry* ram_table;
    size_t reserved2;
    size_t reserved;
    char kernel_filename[32];
    void (*putchar)(int x, int y, char c, uint8_t col);
    int (*check_key)(void);
    void (*reboot)(void);
    void (*sleep_100ms)(void);
    int (*get_file_size)(const char* filename, size_t* size);
    int (*read_file)(const char* filename, void* buffer);
    void (*exit_firmware)(void);

    /*
     * Fills 'out' with up to 'max' of the graphics modes that have a linear framebuffer and direct colour (and
     * are at least 640x480), and returns how many there are. Returns 0 if the firmware has no way to do graphics
     * (or no such modes). This only looks: nothing changes on the screen.
     */
    size_t (*get_video_modes)(struct boot_video_mode* out, size_t max);

    /*
     * Switches to a mode that get_video_modes() gave, passing its 'firmware_id'. After this the text functions
     * above (putchar and co.) must not be used. Returns 0 on success.
     */
    int (*set_video_mode)(size_t firmware_id);
} __attribute__((packed));  

struct kernel_boot_info {
    size_t num_ram_table_entries;
    struct boot_memory_entry* ram_table;

    struct boot_video* video;      /* NULL if the bootloader set no graphics mode */

    size_t partition_id;
    size_t boot_medium;
    size_t firmware_type;

    bool enable_floppy;

    /*
     * The file name (in the SYSTEM folder) of the graphics driver that suits what the bootloader left the display
     * in: VESA.SYS if it set a framebuffer mode, VGA12H.SYS if not. Always null terminated.
     */
    char graphics_driver[16];

} __attribute__((packed));
