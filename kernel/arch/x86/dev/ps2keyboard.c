#include <common.h>
#include <interrupt.h>
#include <log.h>
#include <string.h>
#include <ctype.h>
#include <machine/x86.h>
#include "ps2controller.h"
#include <keycodes.h>
#include <csprng.h>

static const char set1_map_lower_norm[] = 
    "  1234567890-=  QWERTYUIOP[]  ASDFGHJKL;'` \\ZXCVBNM,./ *       "
    "        789-456+1230.";

#define SET1_ENTER          0x1C
#define SET1_BACKSPACE      0x0E
#define SET1_TAB            0x0F
#define SET1_ESCAPE         0x01
#define SET1_SHIFT          0x2A
#define SET1_SHIFT_R        0x36
#define SET1_CTRL           0x1D
#define SET1_EXTENSION      0xE0
#define SET1_CAPS_LOCK      0x3A

#define SET1_EXT_UP_ARROW       0x48
#define SET1_EXT_DOWN_ARROW     0x50
#define SET1_EXT_LEFT_ARROW     0x4B
#define SET1_EXT_RIGHT_ARROW    0x4D

static bool release_mode = false;
static bool control_held = false;
static bool caps_lock_on = false;
static bool extended = false;

static void Ps2KeyboardSetLEDs(void) {
    uint8_t data = caps_lock_on << 2;
    if (Ps2DeviceWrite(0xED, false) != 0) return;
    Ps2DeviceWrite(data, false);
}


#if 0
static uint8_t x86TranslateCharacter(uint8_t scancode) {
    return set1_map_lower_norm[scancode];
}
#else
static inline uint8_t x86TranslateCharacter(uint8_t scancode) {
    /* Give XLAT some love. You paid for the whole CPU, so you might as
     * well use the whole CPU. */
    asm("xlatb"
        : "+a" (scancode)
        : "b" (set1_map_lower_norm)
        : "memory");
    return scancode;
}
#endif

static void x86SendKeystrokeConsole(char c) {
    KeLogPrintf("%c", c);
}

static void Ps2KeyboardTranslateSet1(uint8_t scancode) {
    if (scancode == 0xFA || scancode == 0xFE || scancode == 0xAA) {
        extended = false;
        return;
    }

    if (scancode & 0x80) {
        release_mode = true;
        scancode &= 0x7F;
    }

    uint8_t c = 0;
    if (extended) {
        switch (scancode) {
        case SET1_EXT_UP_ARROW:
            c = KEYCODE_UP_ARROW;
            break;
        case SET1_EXT_DOWN_ARROW:
            c = KEYCODE_DOWN_ARROW;
            break;
        case SET1_EXT_LEFT_ARROW:
            c = KEYCODE_LEFT_ARROW;
            break;
        case SET1_EXT_RIGHT_ARROW:
            c = KEYCODE_RIGHT_ARROW;
            break;
        }
    } else {
        switch (scancode) {
        case SET1_ENTER:
            c = KEYCODE_ENTER;
            break;
        case SET1_BACKSPACE:
            c = KEYCODE_BACKSPACE;
            break;
        case SET1_TAB:
            c = KEYCODE_TAB;
            break;
        case SET1_ESCAPE:
            c = KEYCODE_ESCAPE;
            break;
        case SET1_SHIFT:
            c = KEYCODE_LSHIFT;
            break;
        case SET1_SHIFT_R:
            c = KEYCODE_RSHIFT;
            break;
        case SET1_CTRL:
            c = KEYCODE_LCTRL;
            control_held = !release_mode;
            break;
        case SET1_CAPS_LOCK:
            if (!release_mode) {
                caps_lock_on = !caps_lock_on;
                Ps2KeyboardSetLEDs();
            }
            break;
        default:
            if (scancode < sizeof(set1_map_lower_norm)) {
                c = x86TranslateCharacter(scancode);
            }
        }
    }

    bool send_it = c != 0 && !release_mode;
    release_mode = false;
    if (send_it) {
        if (control_held) {
            if (islower(c) || (c >= '@' && c <= '_' && !isupper(c))) {
                x86SendKeystrokeConsole(c - (islower(c) ? (32 + '@') : '@'));
            }
        } else if (c == KEYCODE_UP_ARROW) {
            x86SendKeystrokeConsole('\x1B');
            x86SendKeystrokeConsole('[');
            x86SendKeystrokeConsole('A');
        } else if (c == KEYCODE_DOWN_ARROW) {
            x86SendKeystrokeConsole('\x1B');
            x86SendKeystrokeConsole('[');
            x86SendKeystrokeConsole('B');
        } else if (c == KEYCODE_RIGHT_ARROW) {
            x86SendKeystrokeConsole('\x1B');
            x86SendKeystrokeConsole('[');
            x86SendKeystrokeConsole('C');
        } else if (c == KEYCODE_LEFT_ARROW) {
            x86SendKeystrokeConsole('\x1B');
            x86SendKeystrokeConsole('[');
            x86SendKeystrokeConsole('D');
        } else {
            x86SendKeystrokeConsole(c);
        }
    }
    extended = false;
}

indirect static void Ps2KeyboardIrqHandler(struct x86_regs*) {
    uint8_t status = inb(0x64);
    if ((status & 0x01) == 0 || (status & 0x20) != 0) {
        return;
    }

    uint8_t scancode = inb(0x60);
    if (scancode == 0xE0) {
        extended = true;
    } else {
        Ps2KeyboardTranslateSet1(scancode);
    }

    KeAddIrqTimeAsCsprngEntropy();
}

static pageable int Ps2KeyboardGetScancodeSet(void) {
    if (Ps2DeviceWrite(0xF0, false) != 0) return -1;
    if (Ps2DeviceWrite(0x00, false) != 0) return -1;

    uint8_t set;
    if (Ps2DeviceRead(&set) != 0) return -1;

    if (set == 0x43 || set == 1) return 1;
    if (set == 0x41 || set == 2) return 2;
    if (set == 0x3F || set == 3) return 3;
    return -1;
}

static pageable int Ps2KeyboardSetScancodeSet(int num) {
    if (Ps2DeviceWrite(0xF0, false) != 0) return -1;
    if (Ps2DeviceWrite((uint8_t)num, false) != 0) return -1;
    
    int result = Ps2KeyboardGetScancodeSet();
    return (result == num) ? 0 : -1;
}

pageable void Ps2InitKeyboard(void) {    
    /* Read controller config to check translation bit. */
    uint8_t config = Ps2ControllerGetConfiguration();
    bool translation_on = (config & (1 << 6)) != 0;
    
    /* If translation is on, disable it. We want set 1 scancodes from the keyboard
     * directly, not set 2 converted by the controller. */
    if (translation_on) {
        config &= ~(1 << 6);
        Ps2ControllerSetConfiguration(config);
    }

    /* Read current scancode set. */
    int current_set = Ps2KeyboardGetScancodeSet();

    /* Make sure we're in set 1. */
    if (current_set != 1) {
        Ps2KeyboardSetScancodeSet(1);
    }

    /* Enable scanning. */
    if (Ps2DeviceWrite(0xF4, false) != 0) {
        KeLogPrintf("[keyboard] WARNING: enable-scanning not ACKed\n");
    }

    /* Flush stray bytes. */
    Ps2ControllerFlushOutputBuffer();

    /* Register handler. */
    KeRegisterInterruptHandler(1, Ps2KeyboardIrqHandler);
}
