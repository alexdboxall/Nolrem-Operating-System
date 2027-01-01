#pragma once

#include "../CLIPDRAW/api.h"
#include "../CLIPDRAW/clipdraw_internal.h"
#include "api.h"

#define DOUBLE_CLICK_MS 400

#define BORDER_WIDTH    3
#define CORNER_WIDTH    12

#define SHADOW_CUT_IN   2
#define TITLEBAR_HEIGHT 20

/* How many windows can be between a window and the desktop. */
#define MAX_NESTED_WIN_DEPTH 6

struct app {
    struct obj_header hdr;
    struct msgbox* mbox;
    struct window* caret_owner;
    int caret_level;                        /* >= 0 means shown (ShowCaret/HideCaret style) */
    bool caret_inverted;                    /* currently in the 'off' phase of the blink */
    uint64_t timeof_last_caret_invert;
    uint64_t caret_timeout_time;            /* pushed into the future on each keypress, etc. */
    struct point caret_location;
    struct size caret_size;
    struct window* win_list_head;
    uint64_t hang_check_time;
    bool synth_wake_pending;                /* a wake-up (WM_CHECK_SYNTH) has been sent and not yet acted on */
};

/*
 * Posted to an application's message box when one of its windows needs painting, so that an application that is
 * waiting for a message wakes up to be given its WM_PAINT. WmAppGetMessage deals with it itself, and it is never
 * returned to the application or sent to a window procedure.
 */
#define WM_CHECK_SYNTH  0xFF00

/* Lives in usermode memory, so it is not an object (the kernel can't count references to something that the
   process can scribble on) and has no header. */
struct uapp {
    app_t krnl_app_ptr;                     /* a handle (from CreateApp()), not a pointer that can be used */
    uint8_t keystate[256 / 8];
    uint16_t modifier_state;
};

struct window_class {
    struct obj_header hdr;
    winproc_t proc;
    struct window_class* next;
    struct window_class* parent;
    struct icon* icon;
    struct cursor* cursor;
    int flags;
    uint8_t extra_ptrs;
    char name[];
};

struct window {
    struct obj_header hdr;
    struct app* app;

    // LOCAL COORDS
    struct rect local_win_bound;
    struct rect local_client_bound;

    // GLOBAL
    struct region win_rgn;
    struct region client_rgn;
    struct region vis_rgn;
    struct region dirty_rgn;
    struct point global_offset_cached;

    /*
     * What a WM_PAINT that is under way is drawing on, which is held between WmBeginPaint() and WmEndPaint() (both under
     * the lock, and set only by those): where on the screen it was allowed to draw (the part of the window that was visible
     * and dirty), and where the window was. The painting itself doesn't take the lock and can take as long as it likes, and
     * it draws with what it was given then, so if the window is moved, or something is put in front of it, in the meantime,
     * it carries on drawing where it was. WmEndPaint() uses these to find out, and to have whatever is there now drawn again.
     */
    bool paint_active;
    struct region paint_rgn;
    struct point paint_offset;

    struct window* next_sibling;
    struct window* first_child;
    struct window* parent;
    struct window* app_next_win;

    struct window_class* winclass;

    struct rect restore_pos;
    int style;

    char* managed_window_text;
    void* extra_ptrs[];
};


void WmLock(void);
void WmUnlock(void);

struct app;

struct dc* WmGetDC(void);
int WmReturnDC(struct dc* dc);
struct app* WmCreateApp(void);
int WmAppGetMessage(struct app* app, struct msg* msg_out, bool peek);
struct dc* WmBeginPaint(struct window* win);
int WmPostMessage(struct msg msg);
void WmEndPaint(struct window* win, struct dc* dc);

/*
 * For a window that has no background of its own (a label, say, that is drawn over what is behind it): paints what its
 * parent would have in the window's place. Call it with the DC from WmBeginPaint() before drawing; it sends the parent a
 * WM_ERASEBKGND using a DC of its own, with this DC's clip, and so doesn't change anything about this one. (It works a
 * level at a time, so if the parent has no background either it can ask its own.) Returns 0, or an error: ENOENT if
 * there is no parent (the desktop), ENOMEM, or what the parent's procedure gave back if it didn't paint.
 */
int WmPaintParentBackground(struct window* win, struct dc* dc);
void WmChangePosition(struct window* win, struct rect local_r, bool lock, bool clear_restore_pos);
struct window* WmCreateWindow(struct app* app, struct window* parent, const char* classname, struct rect local_r, int style, bool lock);
struct window_class* WmOpenWindowClass(const char* name);
struct window_class* WmCreateWindowClass(const char* name, winproc_t proc, int flags);
/* With `extra_ptrs` pointers in each of its windows (window->extra_ptrs[]) for the class to use, counting after any that `parent` has
   (`extra_off_out` is where the class's start, if it is not NULL). */
struct window_class* WmCreateWindowClassEx(const char* name, struct window_class* parent, int extra_ptrs,
    struct icon* icon, struct cursor* cursor, winproc_t proc, int flags, int* extra_off_out);
int WmDefaultWindowProcedure(struct window* win, struct msg msg);
struct window* WmGetDesktop(void);
int WmCallWinProc(struct window* win, struct msg msg);
void WmInvalidateRegion(struct window* win, struct region rgn, bool lock);
void WmInvalidateWindow(struct window* win, bool lock);
struct window* WmGetForegroundWindow();
/* Takes the lock itself, and tells the windows concerned (WM_ACTIVATE, WM_ACTIVATE_APP). NULL is 'none'. */
void WmSetForegroundWindow(struct window* win);

/* For callers that already hold the lock: change it now (WmChangeForegroundWindow), and tell the windows
 * concerned once the lock has been let go of (WmAnnounceActivation, or WmDiscardActivation for no-one). */
struct wm_activation {
    struct window* old_fg;      /* a reference, or NULL if there was no real foreground window before */
    struct window* new_fg;      /* a reference, or NULL if there is none now */
    int how;                    /* WA_ACTIVATE or WA_CLICKACTIVATE: how new_fg got it */
};
void WmChangeForegroundWindow(struct window* win, int how, struct wm_activation* change);
void WmAnnounceActivation(struct wm_activation* change);
void WmDiscardActivation(struct wm_activation* change);
struct window* WmGetToplevelAtPoint(int x, int y, bool lock);
/* Adds a reference (to the desktop, if nothing else is there), which the caller must give back. */
struct window* WmGetDeepestAtPoint(int x, int y, bool lock);
bool WmIsPointInRect(int x, int y, struct rect r);
struct point WmGetMousePositionGlobal(void);
struct rect WmGetGlobalPosition(struct window* win, bool lock);
void WmRaiseToTop(struct window* win, bool lock);
_Noreturn void WmMainloop(void);
int WmHardError(int hard_errno);
void WmHandleMouseInput(uint8_t click_bits, int16_t delta_x, int16_t delta_y, int scrollx, int scrolly);
void WmStartDraggingWindow(struct window* win);
void WmStartResizingWindow(struct window* win, int hit_test_results);
extern bool wm_mainloop_started;
bool WmCheckIfPaintRequired(struct window* win);
bool WmDoesWindowShowBorder(struct window* win);
bool WmIsAncestor(struct window* potential_ancestor, struct window* reference);
int WmDispatchMessage(struct msg msg);
int WmPostOrDispatchMessage(struct msg msg, bool local);
int WmChangeStyle(struct window* win, int style);
bool WmIsAppHung(struct app* app, bool lock);
/* Call (with the lock held) after anything adds to a window's dirty region, so its application wakes up to paint it. */
void WmNotifyDirty(struct window* win);

/*
 * The window manager's application for the process that is running (the one whose system call this is): the
 * application that windows made for the process belong to, and that the process's messages go to. It is made, and
 * given to the process, by the CreateApp() system call (InitUserEnvironment() does it at the start).
 *
 * NULL if there isn't one: the process hasn't made its application yet, or it is a kernel thread, which has no
 * process. The syscalls in syscall/ treat that as 'this process has no application, and can't use windows'.
 *
 * The pointer is borrowed (no reference is added, since the process keeps its application for as long as it
 * runs), as KeGetCurrentProcessApp() describes. If it is to give a counted reference instead, that is
 * WmSysGetApp() in syscall/helpers.c, and nowhere else.
 */
struct app* WmGetAppObjForProcess(void);

/* Supply EITHER `win` or the pair `wc` and `style`. If win != NULL, wc and style ignored. */
int WmAdjustWindowRect(struct rect* rect, struct window* win, struct window_class* wc, int style, int mode);

void WmSetManagedWindowText(struct window* win, const char* text, bool lock);
void WmGetManagedWindowText(struct window* win, char** ptr_to_out_buffer, size_t max, bool lock);
size_t WmGetManagedWindowTextLength(struct window* win, bool lock);

struct font* WmGetSystemFont(void);
struct font* WmGetSystemFontBold(void);

void WmSetMouseBounds(struct rect r);
bool WmIsWindowRemote(struct window* win);

size_t WmGetTextLength(struct window* win);
int WmGetText(struct window* win, char* out_buffer, size_t max);

void WmDrawBorder(struct dc* dc, int w, int h);