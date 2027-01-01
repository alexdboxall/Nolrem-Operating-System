#include <obj.h>
#include <heap.h>
#include <log.h>
#include <mutex.h>
#include <kgfx.h>
#include <input.h>
#include <errno.h>
#include <harderror.h>
#include <_WINMGR/winmgr_internal.h>
#include <string.h>

#define MAX_NESTED_WIN_DEPTH 6

static struct mutex winmgr_lock;
static struct window* foreground_window = NULL;

bool anything_happened = false;

export struct window* WmGetForegroundWindow() {
    return foreground_window;
}

/*
 * Changes which window is in the foreground. The window manager's lock must be held.
 *
 * Nobody can be told about it from in here, as telling a window is a message to its procedure, which needs the lock
 * (see WmDispatchMessage). So `*change` is filled in with what has to be announced, and holds references to what it
 * names. Once the lock is let go of, give it to WmAnnounceActivation() (or WmDiscardActivation() if no-one is to be
 * told). `how` is how the new foreground window got there: WA_ACTIVATE, or WA_CLICKACTIVATE if the user clicked on it.
 *
 * If `win` already is the foreground window nothing changes, and `*change` is empty (and safe to give to either).
 */
void WmChangeForegroundWindow(struct window* win, int how, struct wm_activation* change) {
    change->old_fg = NULL;
    change->new_fg = NULL;
    change->how = how;

    struct window* old_fg = foreground_window;
    if (win == old_fg) {
        return;
    }

    if (old_fg != NULL) {
        WmInvalidateWindow(old_fg, false);
    }
    foreground_window = win;
    if (win != NULL) {
        KeRefObject(win);       /* the foreground window's own */
        KeRefObject(win);       /* the change's */
        change->new_fg = win;
        WmInvalidateWindow(win, false);
    }
    if (old_fg != NULL) {
        if (old_fg == WmGetDesktop()) {
            /* Nothing is told that the desktop stopped being the foreground window. */
            KeDerefObject(old_fg);
        } else {
            change->old_fg = old_fg;    /* the foreground window's reference goes to the change */
        }
    }
}

void WmDiscardActivation(struct wm_activation* change) {
    if (change->old_fg != NULL) {
        KeDerefObject(change->old_fg);
        change->old_fg = NULL;
    }
    if (change->new_fg != NULL) {
        KeDerefObject(change->new_fg);
        change->new_fg = NULL;
    }
}

/*
 * Tells the windows that were involved in a change of foreground window (see WmChangeForegroundWindow), and
 * gives back the references the change holds. The window manager's lock must NOT be held.
 *
 * WM_ACTIVATE goes to the window that lost it (WA_DEACTIVATE) and to the one that gained it (`how`). When the
 * application changes too, WM_ACTIVATE_APP goes the same way. A window that stays within the same application is
 * a switch within it, so the one losing it is told straight away, to keep the order of events. When it is another
 * application's window the message is posted to that application, as that is where it is dealt with. Windows
 * that don't belong to an application can't be posted to, and are told straight away.
 */
void WmAnnounceActivation(struct wm_activation* change) {
    struct window* old_fg = change->old_fg;
    struct window* new_fg = change->new_fg;

    bool app_changed = old_fg == NULL || new_fg == NULL || old_fg->app != new_fg->app;

    if (old_fg != NULL) {
        bool local = old_fg->app == NULL || (new_fg != NULL && old_fg->app == new_fg->app);
        WmPostOrDispatchMessage((struct msg) {
            .win = old_fg,
            .type = WM_ACTIVATE,
            .i_arg = WA_DEACTIVATE,
        }, local);

        if (app_changed && old_fg->app != NULL) {
            WmPostMessage((struct msg) {
                .win = old_fg,
                .type = WM_ACTIVATE_APP,
                .i_arg = WA_DEACTIVATE,
            });
        }
    }
    if (new_fg != NULL) {
        if (app_changed && new_fg->app != NULL) {
            WmDispatchMessage((struct msg) {
                .win = new_fg,
                .type = WM_ACTIVATE_APP,
                .i_arg = WA_ACTIVATE,
            });
        }
        WmDispatchMessage((struct msg) {
            .win = new_fg,
            .type = WM_ACTIVATE,
            .i_arg = change->how,
        });
    }
    WmDiscardActivation(change);
}

export void WmSetForegroundWindow(struct window* win) {
    struct wm_activation change;
    WmLock();
    WmChangeForegroundWindow(win, WA_ACTIVATE, &change);
    WmUnlock();
    WmAnnounceActivation(&change);
}

indirect static void WmCleanupWindow(void* _win) {
    struct window* win = _win;
    KeDerefObject(win->winclass);
    CdFreeRegion(win->paint_rgn);       /* (only there if a paint was never ended) */
    if (win->managed_window_text != NULL) {
        FreeHeap(win->managed_window_text);
    }
    FreeHeap(win);
}

pageable void WmInitWindowSubsystem(void) {
    KeRegisterObjectType(OBJ_WINDOW, WmCleanupWindow);
}

/*
 * The window manager lock is a mutex, not a spinlock, so a thread that holds it can block, and can take a page fault
 * (so the code that runs with it held can be 'pageable'). It can not be taken from an interrupt, nor from anywhere that
 * has a spinlock (or interrupts off), and it is not recursive.
 *
 * It was a spinlock, and that deadlocked: a thread holding it that woke the window manager's thread (which has a higher
 * priority) was switched out, and the window manager's thread then spun on the lock for good, as the holder could not run
 * again. (WmNotifyDirty() wakes it, to say that the desktop needs painting.) A mutex makes the waiter sleep instead.
 *
 * It is a mutex that nothing owns, and there is no priority inheritance: a high priority thread that waits for it
 * waits for as long as it takes whoever holds it to run.
 */
void WmLock(void) {
    while (KeAcquireMutex(&winmgr_lock, TIMEOUT_INFINITE) != 0) {
        /* Only fails if the wait was cancelled. Not holding the lock is not an option. */
    }
}

void WmUnlock(void) {
    KeReleaseMutex(&winmgr_lock);
}

static void WmAssertLocked(void) {
}

export bool WmIsAncestor(struct window* potential_ancestor, struct window* reference) {
    if (reference == potential_ancestor || reference == NULL || potential_ancestor == NULL) {
        return false;
    }
    
    WmAssertLocked();
    while (reference->parent) {
        reference = reference->parent;
        if (reference == potential_ancestor) {
            return true;
        }
    }
    return false;
}

struct rect WmGetGlobalPosition(struct window* win, bool lock) {
    if (lock) WmLock();
    struct rect r = {
        .x = win->global_offset_cached.x,
        .y = win->global_offset_cached.y,
        .w = win->local_win_bound.w,
        .h = win->local_win_bound.h
    };
    if (lock) WmUnlock();
    return r;
}

export void WmInvalidateRegion(struct window* win, struct region rgn, bool lock) {
    if (lock) WmLock();
    anything_happened = true;
    CdUnionRegionInPlace(&win->dirty_rgn, rgn);
    WmNotifyDirty(win);
    struct window* kiddo = win->first_child;
    while (kiddo) {
        WmInvalidateRegion(kiddo, rgn, false);
        kiddo = kiddo->next_sibling;
    }
    if (lock) WmUnlock();
}

export void WmInvalidateWindow(struct window* win, bool lock) {
    if (lock) WmLock();
    WmInvalidateRegion(win, win->win_rgn, false);
    if (lock) WmUnlock();
}

static struct point WmAccumulateScreenOrigin(struct window* win, bool lock) {
    if (lock) WmLock();
    int x = win->local_win_bound.x;
    int y = win->local_win_bound.y;
    for (struct window* p = win->parent; p != NULL; p = p->parent) {
        x += p->local_win_bound.x;
        y += p->local_win_bound.y;
    }
    if (lock) WmUnlock();
    return (struct point) {.x = x, .y = y};
}

/* Whether what `win` draws is kept out of the areas of the siblings in front of it: always for toplevel windows. */
static bool WmClipsSiblings(struct window* win) {
    return win->parent != NULL && (win->parent == WmGetDesktop() || (win->style & WS_CLIPSIBLINGS));
}

/* Whether the children's areas are taken out of what `win` can draw. */
static bool WmClipsChildren(struct window* win) {
    return !!(win->style & WS_CLIPCHILDREN);
}

static bool WmInvalidateExposedRegionOnWindow(struct window* win, struct region* exposed_rgn, bool actually_cover) {
    struct region overlap = CdIntersectRegion(win->win_rgn, *exposed_rgn);
    if (!CdIsRegionEmpty(overlap)) {
        if (actually_cover) {
            CdSubtractRegionInPlace(&win->vis_rgn, overlap);
        } else {
            CdUnionRegionInPlace(&win->vis_rgn, overlap);
        }
        CdUnionRegionInPlace(&win->dirty_rgn, overlap);
        WmNotifyDirty(win);
        CdSubtractRegionInPlace(exposed_rgn, overlap);
        CdFreeRegion(overlap);
        return CdIsRegionEmpty(*exposed_rgn);
    } else {
        CdFreeRegion(overlap);
        return false;
    }
}

/* Applies to `win` and its whole subtree. Children first, since they're in front. */
static bool WmApplyExposureToSubtree(struct window* win, struct region* exposed_rgn, bool actually_cover) {
    struct region claimed = CdIntersectRegion(win->win_rgn, *exposed_rgn);
    if (CdIsRegionEmpty(claimed)) {
        CdFreeRegion(claimed);
        return false;
    }

    /* The whole of `claimed` is opaquely accounted for by this subtree, so nothing
       further back may have it. Do this now, before the children eat into it. */
    CdSubtractRegionInPlace(exposed_rgn, claimed);

    struct region remaining = CdCopyRegion(claimed);
    for (struct window* kiddo = win->first_child; kiddo != NULL; kiddo = kiddo->next_sibling) {
        if (WmApplyExposureToSubtree(kiddo, &remaining, actually_cover)) {
            break;
        }
    }

    /* Whatever the children didn't want belongs to us (all of it, if the children are not taken out of what we draw). */
    struct region* ours = WmClipsChildren(win) ? &remaining : &claimed;
    if (!CdIsRegionEmpty(*ours)) {
        if (actually_cover) {
            CdSubtractRegionInPlace(&win->vis_rgn, *ours);
        } else {
            CdUnionRegionInPlace(&win->vis_rgn, *ours);
        }
        CdUnionRegionInPlace(&win->dirty_rgn, *ours);
        WmNotifyDirty(win);
    }

    CdFreeRegion(remaining);
    CdFreeRegion(claimed);
    return CdIsRegionEmpty(*exposed_rgn);
}

static void WmInvalidateExposedRegion(struct window* win, struct region* exposed_rgn, bool actually_cover) {
    if (!actually_cover) {
        /* Anything still covered by a sibling in front of win stays hidden no matter
           what win just did. Don't let that area leak through to windows behind win
           or the parent — they'd paint over whatever's legitimately on top there. */
        struct window* big_bro = win->parent ? win->parent->first_child : NULL;
        while (big_bro != NULL && big_bro != win) {
            CdSubtractRegionInPlace(exposed_rgn, big_bro->win_rgn);
            if (CdIsRegionEmpty(*exposed_rgn)) {
                return;
            }
            big_bro = big_bro->next_sibling;
        }
    }

    struct window* bro = win->next_sibling;
    while (bro) {
        bool now_empty;
        if (WmClipsSiblings(bro)) {
            now_empty = WmApplyExposureToSubtree(bro, exposed_rgn, actually_cover);
        } else {
            /*
             * `bro` is behind `win`, but it is not kept out of the areas of the windows in front of it, so what `win`
             * does makes no difference to bro's visible region. What is exposed where bro is still isn't for the
             * windows behind bro to have, though, as they are kept out of bro's area (when it is being covered, they
             * lose it anyway).
             */
            if (!actually_cover) {
                struct region overlap = CdIntersectRegion(bro->win_rgn, *exposed_rgn);
                CdSubtractRegionInPlace(exposed_rgn, overlap);
                CdFreeRegion(overlap);
            }
            now_empty = CdIsRegionEmpty(*exposed_rgn);
        }
        if (now_empty) {
            return;
        }
        bro = bro->next_sibling;
    }
    /* A parent that is not kept out of its children's areas has them in its visible region already. */
    if (win->parent && WmClipsChildren(win->parent)) {
        WmInvalidateExposedRegionOnWindow(win->parent, exposed_rgn, actually_cover);
    }
}

static bool WmDoesWindowShowBorderEx(int winstyle, int classflags) {
    bool maximised = !!(winstyle & WS_MAXIMISED);
    bool unrestricted_resize = ((classflags & (CS_NOHZRESIZE | CS_NOVTRESIZE)) == 0);
    bool has_nc = !(classflags & CS_ALLCLIENT);
    return has_nc && (!maximised || !unrestricted_resize);
}

bool WmDoesWindowShowBorder(struct window* win) {
    if (win == NULL || win->winclass == NULL) {
        return false;
    }
    return WmDoesWindowShowBorderEx(win->style, win->winclass->flags);
}

/*
 * The region (in screen coordinates) that children of `parent` are clipped to.
 * This is the parent's client area. Windows whose class is CS_ALLCLIENT have no
 * non-client area (see WmBeginPaint), so for those the client area is the whole
 * window. The returned region is borrowed from `parent` - do not free it.
 *
 * Both regions are themselves already clipped against the parent's own parent
 * (see WmSetInternalWindowBounds), so clipping against this clips against every
 * ancestor, not just the immediate one.
 */
static struct region WmGetChildClipRegion(struct window* parent) {
    if (parent->winclass->flags & CS_ALLCLIENT) {
        return parent->win_rgn;
    }
    return parent->client_rgn;
}


#define ADJUST_CLIENT_TO_OUTER  (-1)
#define ADJUST_OUTER_TO_CLIENT  ( 1)

/* Supply EITHER `win` or the pair `wc` and `style`. If win != NULL, wc and style ignored. */
export pageable int WmAdjustWindowRect(struct rect* rect, struct window* win, struct window_class* wc, int style, int mode) {
    if (rect == NULL) {
        return EINVAL;
    }
    if (win == NULL && wc == NULL) {
        return EINVAL;
    }
    if (mode != ADJUST_CLIENT_TO_OUTER && mode != ADJUST_OUTER_TO_CLIENT) {
        return EINVAL;
    }
    bool has_border;
    bool all_client;
    if (win == NULL) {
        has_border = WmDoesWindowShowBorderEx(style, wc->flags);
        all_client = !!(wc->flags & CS_ALLCLIENT);
    } else {
        has_border = WmDoesWindowShowBorder(win);
        all_client = !!(win->winclass->flags & CS_ALLCLIENT);
    }
    if (all_client) {
        return 0;
    }
    int border_width = has_border ? BORDER_WIDTH : 0;
    int shadow = has_border ? SHADOW_CUT_IN : 0;
    rect->x += mode * (border_width);
    rect->y += mode * (border_width + TITLEBAR_HEIGHT);
    rect->w = MAX(0, rect->w - mode * (border_width * 2 + shadow));
    rect->h = MAX(0, rect->h - mode * (border_width * 2 + TITLEBAR_HEIGHT + shadow));
    return 0;
}

/*
 * Requires the parent's win_rgn/client_rgn to be up to date. That holds for
 * WmCreateWindow (the parent already exists) and for WmChangePosition (a window
 * is updated before the recursion into its children).
 */
static pageable no_inline void WmSetInternalWindowBounds(struct window* win, struct rect local_r) {
    win->local_win_bound = local_r;
    win->local_client_bound = local_r;
    WmAdjustWindowRect(&win->local_client_bound, win, NULL, 0, ADJUST_OUTER_TO_CLIENT);
    win->global_offset_cached = WmAccumulateScreenOrigin(win, false);

    struct region raw_win_rgn = CdCreateRectRegion(
        win->global_offset_cached.x,
        win->global_offset_cached.y,
        win->local_win_bound.w,
        win->local_win_bound.h
    );
    struct region raw_client_rgn = CdCreateRectRegion(
        win->global_offset_cached.x + win->local_client_bound.x - win->local_win_bound.x,
        win->global_offset_cached.y + win->local_client_bound.y - win->local_win_bound.y,
        win->local_client_bound.w,
        win->local_client_bound.h
    );

    /* A child must never extend past its parent's client area. */
    if (win->parent != NULL) {
        win->win_rgn = CdIntersectRegion(raw_win_rgn, WmGetChildClipRegion(win->parent));
        CdFreeRegion(raw_win_rgn);
    } else {
        win->win_rgn = raw_win_rgn;
    }

    /* The client area is always a subset of the (clipped) window. */
    win->client_rgn = CdIntersectRegion(raw_client_rgn, win->win_rgn);
    CdFreeRegion(raw_client_rgn);
}

static void WmClipOurVisibility(struct window* win) {
    /* 
     * Clip against earlier siblings. 
     * Do this if `win` is a toplevel, or WS_CLIPSIBLINGS set.
     */
    struct window* big_bro = WmClipsSiblings(win) ? win->parent->first_child : NULL;
    while (big_bro != NULL && big_bro != win) {
        CdSubtractRegionInPlace(&win->vis_rgn, big_bro->win_rgn);
        if (CdIsRegionEmpty(win->vis_rgn)) {
            break;
        }
        big_bro = big_bro->next_sibling;
    }

    /* 
     * Clip against children.
     * Do this if WS_CLIPCHILDREN is set.
     */
    struct window* kiddo = WmClipsChildren(win) ? win->first_child : NULL;
    while (kiddo != NULL) {
        CdSubtractRegionInPlace(&win->vis_rgn, kiddo->win_rgn);
        if (CdIsRegionEmpty(win->vis_rgn)) {
            break;
        }
        kiddo = kiddo->next_sibling;
    }
}

export pageable void WmChangePosition(struct window* win, struct rect local_r, bool lock, bool clear_restore_pos) {
    if (lock) WmLock();

    anything_happened = true;

    /* The easy bit. */
    struct region old_win_bounds = win->win_rgn;
    CdFreeRegion(win->client_rgn);
    WmSetInternalWindowBounds(win, local_r);

    if (clear_restore_pos) {
        /* 
         * Unless it's a change position as part of a maximise/restore, we 
         * should clear the stale restore pos (so a future restore doesn't
         * use it).
         */
        win->restore_pos = win->local_win_bound;
    }
    
    /* Add to visible regions of what we exposed. */
    struct region exposed_rgn = CdSubtractRegion(old_win_bounds, win->win_rgn);
    if (!CdIsRegionEmpty(exposed_rgn)) {
        WmInvalidateExposedRegion(win, &exposed_rgn, false);
    }
    CdFreeRegion(exposed_rgn);

    /* Remove from the visible regions of what we covered. */
    struct region covered_rgn = CdSubtractRegion(win->win_rgn, old_win_bounds);
    if (!CdIsRegionEmpty(covered_rgn)) {
        WmInvalidateExposedRegion(win, &covered_rgn, true);
    }
    CdFreeRegion(covered_rgn);
    CdFreeRegion(old_win_bounds);       /* this clears old win->win_rgn */   

    /* Make the window dirty. */
    CdFreeRegion(win->dirty_rgn);
    win->dirty_rgn = CdCopyRegion(win->win_rgn);
    WmNotifyDirty(win);

    /* 
     * Tell all the children that their parents moved and to update their
     * regions also.
     */
    struct window* kiddo = win->first_child;
    while (kiddo) {
        WmChangePosition(kiddo, kiddo->local_win_bound, false, true);
        kiddo = kiddo->next_sibling;
    }

    /* Figure out our own visible region. */
    CdFreeRegion(win->vis_rgn);
    win->vis_rgn = CdCopyRegion(win->win_rgn);
    WmClipOurVisibility(win);


    if (lock) WmUnlock();
}

export int WmCallWinProc(struct window* win, struct msg msg) {
    return win->winclass->proc(win, msg);
}

export pageable struct window* WmCreateWindow(struct app* app, struct window* parent, const char* classname, struct rect local_r, int style, bool lock) {
    if (style == WS_DEFAULT) {
        style = WS_DEFAULT_CLIP;
    }
    
    struct window_class* wc = WmOpenWindowClass(classname);
    if (wc == NULL) {
        return NULL;
    }
    
    struct window* win = AllocHeap(sizeof(struct window) + wc->extra_ptrs * sizeof(void*));
    if (win == NULL) {
        KeDerefObject(wc);      /* WmOpenWindowClass took a reference for the window we failed to make */
        return NULL;
    }
    /* The extra pointers are the application's to use and are expected to start as NULL, and app_next_win is only set
       for windows that have an app; the heap gives back what it last held (0xCC) otherwise. */
    memset(win, 0, sizeof(struct window) + wc->extra_ptrs * sizeof(void*));
    KeInitObject(win, OBJ_WINDOW);

    if (lock) WmLock();

    struct window* par = parent;
    int depth = 0;
    while (par != NULL) {
        par = par->parent;
        ++depth;
    }
    if (depth > MAX_NESTED_WIN_DEPTH) {
        if (lock) WmUnlock();
        /* Don't deref as the win->winclass not set yet and the cleanup code
         * would try to free that. */
        FreeHeap(win);
        KeDerefObject(wc);      /* ... which also means nothing else will give back our class reference */
        return NULL;
    }

    anything_happened = true;

    /* Link into the app's window list. */
    if (app != NULL) {
        win->app_next_win = app->win_list_head;
        app->win_list_head = win;
        KeRefObject(app);
    }
   
    win->app = app;
    win->restore_pos = local_r;
    win->style = style;
    win->winclass = wc;
    win->first_child = NULL;
    win->parent = parent;
    win->managed_window_text = NULL;
    win->next_sibling = parent ? parent->first_child : NULL;
    if (parent) {
        parent->first_child = win;
    }

    WmSetInternalWindowBounds(win, local_r);

    struct region covered_rgn = CdCopyRegion(win->win_rgn);
    if (!CdIsRegionEmpty(covered_rgn)) {
        WmInvalidateExposedRegion(win, &covered_rgn, true);
    }

    CdFreeRegion(covered_rgn);
    win->dirty_rgn = CdCopyRegion(win->win_rgn);
    win->vis_rgn = CdCopyRegion(win->win_rgn);
    WmClipOurVisibility(win);
    WmNotifyDirty(win);

    /* A new toplevel window comes up in front, and is the one the user is working with. */
    struct wm_activation activation;
    activation.old_fg = NULL;
    activation.new_fg = NULL;
    if (parent != NULL && parent == WmGetDesktop()) {
        WmChangeForegroundWindow(win, WA_ACTIVATE, &activation);
    }
    
    if (lock) WmUnlock();

    WmDispatchMessage((struct msg) {
        .win = win,
        .type = WM_CREATE,
    });

    if (lock) {
        WmAnnounceActivation(&activation);
    } else {
        /* The caller still has the lock, so can't be told (nor can it be done from in here). */
        WmDiscardActivation(&activation);
    }

    return win;
}

/* Recomputes vis_rgn for win and its whole subtree from scratch (copy of win_rgn,
   clipped against own earlier siblings and own children), and marks whatever
   newly became visible as dirty. Only valid to call on a window (and its
   descendants) that currently has nothing external occluding it - e.g. right
   after it's been made topmost among its own siblings. */
static void WmRecomputeVisibilityRecursive(struct window* win) {
    struct region old_vis = win->vis_rgn;
    win->vis_rgn = CdCopyRegion(win->win_rgn);
    WmClipOurVisibility(win);

    struct region newly_visible = CdSubtractRegion(win->vis_rgn, old_vis);
    if (!CdIsRegionEmpty(newly_visible)) {
        CdUnionRegionInPlace(&win->dirty_rgn, newly_visible);
        WmNotifyDirty(win);
    }
    CdFreeRegion(newly_visible);
    CdFreeRegion(old_vis);

    for (struct window* kiddo = win->first_child; kiddo != NULL; kiddo = kiddo->next_sibling) {
        WmRecomputeVisibilityRecursive(kiddo);
    }
}

export void WmRaiseToTop(struct window* win, bool lock) {
    if (lock) WmLock();

    anything_happened = true;

    if (win->parent != NULL && win->parent->first_child != win) {
        /* Unlink win, then relink it at the front of its parent's child list. */
        struct window* prev = win->parent->first_child;
        while (prev->next_sibling != win) {
            prev = prev->next_sibling;
        }
        prev->next_sibling = win->next_sibling;
        win->next_sibling = win->parent->first_child;
        win->parent->first_child = win;

        /* win, and everything in its subtree, is now topmost among its top-level
           siblings - nothing outside the subtree can occlude any of it any more.
           Recompute vis_rgn for win AND its descendants, so children like B get
           back whatever area was stolen while something else (e.g. C) covered
           them. */
        WmRecomputeVisibilityRecursive(win);

        /* Whatever win now sits in front of needs win's shape punched out of its
           vis_rgn. Reuses the same pass WmChangePosition/WmCreateWindow use for
           "covered". For siblings that were already behind win, this is a no-op -
           their vis_rgn already excludes win's shape from when win was first
           created/positioned there. */
        struct region covered_rgn = CdCopyRegion(win->win_rgn);
        WmInvalidateExposedRegion(win, &covered_rgn, true);
        CdFreeRegion(covered_rgn);
    }

    if (lock) WmUnlock();
}

export bool WmCheckIfPaintRequired(struct window* win) {
    if (CdIsRegionEmpty(win->dirty_rgn)) {
        return false;
    }
    if (CdIsRegionEmpty(win->vis_rgn)) {
        return false;
    }
    struct region invl_rgn = CdIntersectRegion(win->vis_rgn, win->dirty_rgn);
    bool empty = CdIsRegionEmpty(invl_rgn);
    CdFreeRegion(invl_rgn);
    return !empty;
}

extern void WmInitDcCache(void);
extern void WmInitWindowClassSubsystem();
extern void WmInitDesktopWindowSubsystem();
extern void WmInitAppSubsystem();
extern void WmInitWindowSubsystem();

indirect export pageable void InitDriver(void) {
    KeInitStaticMutex(&winmgr_lock);

    struct graphics_driver* kgfx = KeGetKernelGraphicsDriver();
    struct graphics_capabilities caps = kgfx->get_capabilities(kgfx);
    WmSetMouseBounds((struct rect) {
        .x = 0,
        .y = 0,
        .w = caps.screen_w_px,
        .h = caps.screen_h_px
    });

     /*
     * The kernel owns the system message box and the hardware hooks; this is
     * where the window manager takes on the jobs that need a user interface.
     */
    KeSetMouseHandler(WmHandleMouseInput);
    KeSetHardErrorHandler(WmHardError);

    WmInitDcCache();
    WmInitWindowSubsystem();
    WmInitWindowClassSubsystem();
    WmInitDesktopWindowSubsystem();    
    WmInitAppSubsystem();
}

/*
 * Makes everything that is visible in `rgn` (screen coordinates), in `win` and in the windows below it, dirty. The lock must
 * be held. A window's visible region is only what it owns (what is in front of it, and its children, are taken out), so
 * every part of `rgn` is the business of exactly one window.
 */
static void WmInvalidateScreenRegion(struct window* win, struct region rgn) {
    struct region overlap = CdIntersectRegion(win->vis_rgn, rgn);
    if (!CdIsRegionEmpty(overlap)) {
        CdUnionRegionInPlace(&win->dirty_rgn, overlap);
        WmNotifyDirty(win);
        anything_happened = true;
    }
    CdFreeRegion(overlap);

    for (struct window* kiddo = win->first_child; kiddo != NULL; kiddo = kiddo->next_sibling) {
        WmInvalidateScreenRegion(kiddo, rgn);
    }
}

/*
 * What the window was told to paint is not the whole of what a paint does: it isn't over until it returns, and a window
 * can be moved or covered by then (see `paint_rgn` of struct window). Whatever it drew that it was not entitled to by the
 * time it finished (it is not in the window's visible region now, or the window is not where it was) is somebody else's
 * pixels now, and they were already drawn, and so aren't dirty. So this makes them dirty, and they get drawn again, by
 * whoever has them now. The window itself is dirty already in its new place (that is what moving it does), and
 * whatever it was no longer able to draw, because it is covered, is done by the one that covers it.
 */
export void WmEndPaint(struct window* win, struct dc* dc) {
    WmLock();
    if (win->paint_active) {
        struct region stale;
        if (win->paint_offset.x == win->global_offset_cached.x && win->paint_offset.y == win->global_offset_cached.y) {
            struct region still_ok = CdIntersectRegion(win->paint_rgn, win->vis_rgn);
            stale = CdSubtractRegion(win->paint_rgn, still_ok);
            CdFreeRegion(still_ok);
        } else {
            stale = CdCopyRegion(win->paint_rgn);
        }
        CdFreeRegion(win->paint_rgn);
        win->paint_rgn = (struct region) {0};
        win->paint_active = false;

        if (CdIsRegionBad(stale)) {
            /* Out of memory: no way to say which part, so it is all of it. */
            stale = CdEverythingRegion();
        }
        if (!CdIsRegionEmpty(stale)) {
            struct window* desktop = WmGetDesktop();
            if (desktop != NULL) {
                WmInvalidateScreenRegion(desktop, stale);
            }
        }
        CdFreeRegion(stale);
    }
    WmUnlock();
    WmReturnDC(dc);
}

pageable no_inline void WmSetManagedWindowText(struct window* win, const char* text, bool lock) {
    if (lock) WmLock();
    if (win->managed_window_text != NULL) {
        FreeHeap(win->managed_window_text);
    }
    if (text == NULL) {
        win->managed_window_text = NULL;
    } else {
        win->managed_window_text = KeStrdup(text);
    }
    if (lock) WmUnlock();
}

/* TODO: remove the ability for it to do unbounded - let caller use WmGetManagedWindowTextLength */
pageable no_inline void WmGetManagedWindowText(struct window* win, char** ptr_to_out_buffer, size_t max, bool lock) {
    if (ptr_to_out_buffer == NULL) {
        return;
    }
    if (lock) WmLock();
    if (*ptr_to_out_buffer == NULL) {
        *ptr_to_out_buffer = win->managed_window_text == NULL ? NULL : KeStrdup(win->managed_window_text);
    } else if (max > 0) {
        /* A window that has never been given any text has none, which reads as an empty string. */
        const char* text = win->managed_window_text == NULL ? "" : win->managed_window_text;
        strncpy(*ptr_to_out_buffer, text, max - 1);
        (*ptr_to_out_buffer)[max - 1] = 0;
    }
    if (lock) WmUnlock();
}

pageable no_inline size_t WmGetManagedWindowTextLength(struct window* win, bool lock) {
    if (lock) WmLock();
    size_t retv = 0;
    if (win->managed_window_text != NULL) {
        retv = strlen(win->managed_window_text);
    }
    if (lock) WmUnlock();
    return retv;
}

pageable size_t WmGetTextLength(struct window* win) {
    WmLock();
    bool remote = WmIsWindowRemote(win);
    if (remote) {
        size_t len = WmGetManagedWindowTextLength(win, false);
        WmUnlock();
        return len;
    } else {
        WmUnlock();
        return WmDispatchMessage((struct msg) {
            .win = win,
            .type = WM_GETWINTEXTLEN,
        });
    }
}

pageable int WmGetText(struct window* win, char* out_buffer, size_t max) {
    WmLock();
    bool remote = WmIsWindowRemote(win);
    if (remote) {
        WmGetManagedWindowText(win, &out_buffer, max, false);
        WmUnlock();
        return 0;
    } else {
        WmUnlock();
        if (max > INT32_MAX - 1) {
            return ENAMETOOLONG;
        }
        return WmDispatchMessage((struct msg) {
            .win = win,
            .type = WM_GETWINTEXT,
            .p_arg = out_buffer,
            .i_arg = max
        });
    }
}

/*
 * Returns NULL if there is no DC to paint with (out of memory). Nothing has been changed then, so the
 * window is still dirty and will be painted when there is memory again; callers must not paint or call
 * WmEndPaint.
 */
export int WmPaintParentBackground(struct window* win, struct dc* dc) {
    if (win == NULL || dc == NULL) {
        return EINVAL;
    }
    struct dc* parent_dc = WmGetDC();
    if (parent_dc == NULL) {
        return ENOMEM;
    }

    WmLock();
    struct window* parent = win->parent;
    if (parent == NULL) {
        WmUnlock();
        WmReturnDC(parent_dc);
        return ENOENT;
    }
    KeRefObject(parent);        /* the procedure runs without the lock */
    int origin_x = parent->global_offset_cached.x + parent->local_client_bound.x - parent->local_win_bound.x;
    int origin_y = parent->global_offset_cached.y + parent->local_client_bound.y - parent->local_win_bound.y;
    WmUnlock();

    /* A DC of its own, so that nothing the parent does to it (a translation, or a scale) is left behind on the caller's. The
       clip is in screen coordinates, so it is the same whichever of them is drawing. */
    struct region clip = CdGetCopyOfClipRegion(dc);
    CdSetClipRegion(parent_dc, clip);
    CdFreeRegion(clip);
    CdSetTranslation(parent_dc, origin_x, origin_y);

    int retv = WmDispatchMessage((struct msg) {
        .type = WM_ERASEBKGND,
        .win = parent,
        .p_arg = parent_dc,
    });
    KeDerefObject(parent);
    WmReturnDC(parent_dc);
    return retv;
}

export struct dc* WmBeginPaint(struct window* win) {
    /* First, so that giving up leaves the dirty region alone. */
    struct dc* dc = WmGetDC();
    if (dc == NULL) {
        return NULL;
    }

    /*
     * The regions here are freed and replaced by the window manager's thread whenever a window is moved, raised or
     * invalidated (with the lock held), and this runs on the application's thread, so without the lock it could read
     * or free a region that is already gone, or lose an invalidation made while it was working.
     */
    WmLock();
    struct region invl_rgn = CdIntersectRegion(win->vis_rgn, win->dirty_rgn);

    struct region new_dirty = CdSubtractRegion(win->dirty_rgn, invl_rgn);
    CdFreeRegion(win->dirty_rgn);
    win->dirty_rgn = new_dirty;

    /* What this paint will have drawn on, for WmEndPaint() (a second one begun before the first ends adds to it). */
    if (win->paint_active) {
        CdUnionRegionInPlace(&win->paint_rgn, invl_rgn);
    } else {
        win->paint_rgn = CdCopyRegion(invl_rgn);
        win->paint_active = true;
    }
    win->paint_offset = win->global_offset_cached;

    CdRestrictClipRegion(dc, invl_rgn);
    CdFreeRegion(invl_rgn);

    CdSetTranslation(dc, win->global_offset_cached.x, win->global_offset_cached.y);
    bool has_nonclient = !(win->winclass->flags & CS_ALLCLIENT);
    WmUnlock();

    if (has_nonclient) {
        KeLogPrintf("Dispatching WM_NCPAINT...\n");
        WmDispatchMessage((struct msg) {
            .type = WM_NCPAINT,
            .p_arg = dc,
            .win = win,
        });
        WmLock();
        CdSetTranslation(dc, 0, 0);
        if (win->global_offset_cached.x != win->paint_offset.x || win->global_offset_cached.y != win->paint_offset.y) {
            /*
             * The window was moved while the non-client area was being painted (which is not done with the lock). The
             * clip is where it was, and the window is not, so drawing the client area now would put the contents of the
             * new place into the old one. The window is dirty in full in its new place, so it will be painted again there.
             * (What the non-client paint did where it was is cleaned up by WmEndPaint().)
             */
            CdSetClipRegion(dc, (struct region) {0});
        } else {
            /* Not what has been put in front of it since (a part of the clip that was visible may not be now). */
            CdRestrictClipRegion(dc, win->vis_rgn);
        }
        CdRestrictClipRegion(dc, win->client_rgn);
        int cx = win->global_offset_cached.x + (win->local_client_bound.x - win->local_win_bound.x);
        int cy = win->global_offset_cached.y + (win->local_client_bound.y - win->local_win_bound.y);
        WmUnlock();
        CdSetTranslation(dc, cx, cy);
    }

    WmCallWinProc(win, (struct msg) {
        .type = WM_ERASEBKGND,
        .p_arg = dc,
        .win = win
    });
    
    return dc;
}

int WmChangeStyle(struct window* win, int style) {
    return 0; (void) win; (void) style;
}
