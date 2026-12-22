
#include <obj.h>
#include <heap.h>
#include <log.h>
#include <mutex.h>
#include <msgbox.h>
#include <vfs.h>
#include <timer.h>
#include <errno.h>
#include <cpu.h>
#include <string.h>
#include <spinlock.h>
#include <arch.h>
#include <fcntl.h>
#include <interrupt.h>
#include <vmm.h>
#include <thread.h>
#include <scheduler.h>
#include <kgfx.h>
#include <phys.h>
#include <stdatomic.h>
#include <_WINMGR/winmgr_internal.h>

/*
 * Called by the page fault handler when it can't carry on (out of memory, or the disk has failed), so this can't
 * rely on being able to read anything in: nothing that it reaches may be 'pageable'. That is:
 *   - WmHardError() itself, and WmGetDesktop() (desktop.c);
 *   - CdStartVideoUpdate(), CdEndVideoUpdate(), CdRemoveMouse() and CdDrawMouse(), with all of mouse.c in ClipDraw (they
 *     take video_lock, a spinlock, too, so they couldn't fault anyway);
 *   - the graphics driver's fill_rect() and draw_string(), which are in another module (VESA.SYS, VGA12H.SYS...);
 *   - the kernel's message box and colour functions.
 * (It draws with no fonts or device contexts, for the same reason: there may be no memory to make them with.)
 */
indirect int WmHardError(int herrno) {
    KeAcquireScheduler();
    KeReleaseIrqPrevent();      /* scheduler takes this - need to release it to get mouse */

    struct msgbox* sysbox = KeGetSystemMessageBox();
    struct graphics_driver* drv = KeGetKernelGraphicsDriver();
    int sw = WmGetDesktop()->local_client_bound.w;
    int sh = WmGetDesktop()->local_client_bound.h;
    CdStartVideoUpdate(0, 0, sw, sh);
    drv->fill_rect(drv, sw / 2 - 200 + 10, sh / 2 - 100 + 10, sw / 2 + 210, sh / 2 + 110, BlackColour());
    drv->fill_rect(drv, sw / 2 - 200, sh / 2 - 100, sw / 2 + 200, sh / 2 + 100,  SystemColour());
    drv->fill_rect(drv, sw / 2 - 200 + 3, sh / 2 - 100 + 3, sw / 2 + 200 - 3, sh / 2 + 100 - 3, WhiteColour());

    char* msg1 = "System Error";
    char* msg2 = "";
    char* msg3 = "";
    if (herrno == ENOMEM) {
        msg1 = "System Error - Out of Memory";
        msg2 = "For Nolrem to continue to operate, memory";
        msg3 = "must be freed by closing a program.";
    } else if (herrno == EIO) {
        msg1 = "System Error - Disk Error";
        msg2 = "A disk error occured while performing a critical";
        msg3 = "operation. Ensure the disk is inserted.";
    }
    /* No fonts or device contexts here (the system may be out of memory): the driver's own font, if it has one. */
    if (drv->draw_string != NULL) {
        drv->draw_string(drv, sw / 2 - 200 + 20, sh / 2 - 100 + 20, 8, BlackColour(), msg1, true, false);
        drv->draw_string(drv, sw / 2 - 200 + 20, sh / 2 - 100 + 50, 8, BlackColour(), msg2, false, false);
        drv->draw_string(drv, sw / 2 - 200 + 20, sh / 2 - 100 + 65, 8, BlackColour(), msg3, false, false);
    }
    CdEndVideoUpdate(0, 0, sw, sh);

    while (true) {
        struct msg msg;
        int res = KeGetMessage(sysbox, &msg, TIMEOUT_INFINITE);
        if (res != 0) {
            continue;
        }

        switch (msg.type) {
        case SYSMSG_MOUSEEVENT: {
            int mx = msg.rect_arg.x;
            int my = msg.rect_arg.y;
            int btn = msg.i_arg;
            (void) btn;
            
            CdRemoveMouse();
            CdDrawMouse(mx, my);
            break;
        }
        }
    }
}