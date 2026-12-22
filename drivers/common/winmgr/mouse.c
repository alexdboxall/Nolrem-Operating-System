
#include <obj.h>
#include <heap.h>
#include <log.h>
#include <msgbox.h>
#include <scheduler.h>
#include <mutex.h>
#include <_WINMGR/winmgr_internal.h>

static struct rect mouse_bounds = {.x = 0, .y = 0, .w = 640, .h = 480};
static int mouse_x = 320 - 4;
static int mouse_y = 240 - 8;
 
struct graphics_driver;

static void WmBoundMouse(int* x, int* y, struct rect* mouse_bounds) {
    if (*x < mouse_bounds->x) *x = mouse_bounds->x;
    if (*y < mouse_bounds->y) *y = mouse_bounds->y;
    if (*x >= mouse_bounds->x + mouse_bounds->w) *x = mouse_bounds->x + mouse_bounds->w - 1;
    if (*y >= mouse_bounds->y + mouse_bounds->h) *y = mouse_bounds->y + mouse_bounds->h - 1;
}

export struct point WmGetMousePositionGlobal(void) {
    return (struct point) {.x = mouse_x, .y = mouse_y};
}

/* To be called during initialisation only - this isn't thread safe. */
void WmSetMouseBounds(struct rect r) {
    mouse_bounds = r;
}

/* Called from the mouse interrupt, so it must stay locked (and so must everything it calls). The cursor is drawn later,
 * by WmMainloop(), which is why that and the code that handles the mouse messages is locked as well. */
indirect void WmHandleMouseInput(uint8_t click_bits, int16_t delta_x, int16_t delta_y, int scrollx, int scrolly) {
    int new_mx = mouse_x + delta_x;
    int new_my = mouse_y + delta_y;
    bool moved = new_mx != mouse_x || new_my != mouse_y;
    WmBoundMouse(&new_mx, &new_my, &mouse_bounds);

    if (moved) {
        mouse_x = new_mx;
        mouse_y = new_my;
    }

    if (wm_mainloop_started) {
        struct msg new_mouse_message = {
            .type = SYSMSG_MOUSEEVENT,
            .i_arg = click_bits,
            .rect_arg.x = mouse_x,
            .rect_arg.y = mouse_y
        };

        KePostMessageIrq(new_mouse_message);
    }

    (void) scrollx;
    (void) scrolly;
}
