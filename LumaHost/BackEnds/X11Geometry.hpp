/*
 * X11Geometry.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <algorithm>
#include <cstring>
#include "IUiBackend.hpp"

/****************************************************************
    X11Geometry.hpp - read and set position and size of a toplevel
    X11 window (shared by the X11 based UI backends).

    The position is the one of the client area on the screen. To get
    it back to the same place the window gets StaticGravity, otherwise
    the window manager would take the position for the one of the
    frame and the window would move down by the title bar each time
    a session is saved and loaded.
****************************************************************/

namespace x11geo {

// size and position of the client area on the screen
inline bool query(Display* dpy, Window win, UiGeometry& g) {
    if (!dpy || !win) return false;
    Window root, child;
    int x, y, rx, ry;
    unsigned int w, h, bw, depth;
    if (!XGetGeometry(dpy, win, &root, &x, &y, &w, &h, &bw, &depth)) return false;
    if (!XTranslateCoordinates(dpy, win, root, 0, 0, &rx, &ry, &child)) return false;
    if (w < 1 || h < 1) return false;
    g.x = rx; g.y = ry; g.w = (int)w; g.h = (int)h;
    return true;
}

// Move and resize a window that is not shown yet (or is shown). The size is
// kept within the size hints of the window; a window with a fixed size is only
// moved. The position is kept on the screen.
// Returns true when the window was resized; out then holds the size that was set.
inline bool apply(Display* dpy, Window win, const UiGeometry& in, UiGeometry* out = nullptr) {
    if (!dpy || !win || in.w < 1 || in.h < 1) return false;

    XSizeHints hints;
    long supplied = 0;
    std::memset(&hints, 0, sizeof(hints));
    if (!XGetWMNormalHints(dpy, win, &hints, &supplied)) std::memset(&hints, 0, sizeof(hints));

    const bool fixed = (hints.flags & PMinSize) && (hints.flags & PMaxSize) &&
                       hints.min_width == hints.max_width && hints.min_height == hints.max_height;

    int w = in.w, h = in.h;
    if (hints.flags & PMinSize) { w = std::max<int>(w, hints.min_width); h = std::max<int>(h, hints.min_height); }
    if (hints.flags & PMaxSize) { w = std::min<int>(w, hints.max_width); h = std::min<int>(h, hints.max_height); }

    const int sw = DisplayWidth(dpy, DefaultScreen(dpy));
    const int sh = DisplayHeight(dpy, DefaultScreen(dpy));
    int x = std::clamp(in.x, 0, std::max<int>(0, sw - 100));
    int y = std::clamp(in.y, 0, std::max<int>(0, sh - 100));

    hints.flags |= USPosition | PWinGravity;
    hints.x = x; hints.y = y;
    hints.win_gravity = StaticGravity;
    if (!fixed) {
        hints.flags |= USSize;
        hints.width = w; hints.height = h;
    }
    XSetWMNormalHints(dpy, win, &hints);

    if (fixed) XMoveWindow(dpy, win, x, y);
    else       XMoveResizeWindow(dpy, win, x, y, w, h);
    if (out) { out->x = x; out->y = y; out->w = w; out->h = h; }
    return !fixed;
}

// Before a hidden window is mapped again: without a position the window manager
// places it anew (a transient one in the middle of its owner). The size stays
// the one the window has now, it may have changed while it was hidden.
inline void restore_position(Display* dpy, Window win, const UiGeometry& last) {
    Window root;
    int x, y;
    unsigned int w, h, bw, depth;
    if (!dpy || !win || !XGetGeometry(dpy, win, &root, &x, &y, &w, &h, &bw, &depth)) return;
    apply(dpy, win, UiGeometry{last.x, last.y, (int)w, (int)h});
}

// The top level window of the application a window is in: the highest ancestor
// the window manager manages (it has WM_STATE), not its frame and not the root.
inline Window client_toplevel(Display* dpy, Window w) {
    if (!dpy || !w) return 0;
    const Atom wm_state = XInternAtom(dpy, "WM_STATE", True);
    Window best = 0, cur = w;
    for (int i = 0; i < 32 && cur; ++i) {
        if (wm_state != None) {
            Atom type = None;
            int fmt = 0;
            unsigned long n = 0, after = 0;
            unsigned char* data = nullptr;
            if (XGetWindowProperty(dpy, cur, wm_state, 0, 0, False, AnyPropertyType,
                                   &type, &fmt, &n, &after, &data) == Success) {
                if (data) XFree(data);
                if (type != None) best = cur;
            }
        }
        Window root = 0, parent = 0, *kids = nullptr;
        unsigned int nk = 0;
        if (!XQueryTree(dpy, cur, &root, &parent, &kids, &nk)) break;
        if (kids) XFree(kids);
        if (!parent || parent == root) { if (!best) best = cur; break; }
        cur = parent;
    }
    return best;
}

// Keep win above owner (the window manager does it), owner 0: no relation.
inline void set_transient(Display* dpy, Window win, unsigned long owner) {
    if (!dpy || !win) return;
    if (owner && (Window)owner != win) XSetTransientForHint(dpy, win, (Window)owner);
    else XDeleteProperty(dpy, win, XInternAtom(dpy, "WM_TRANSIENT_FOR", False));
}

} // namespace x11geo
