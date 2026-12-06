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
    if (hints.flags & PMinSize) { w = std::max(w, hints.min_width); h = std::max(h, hints.min_height); }
    if (hints.flags & PMaxSize) { w = std::min(w, hints.max_width); h = std::min(h, hints.max_height); }

    const int sw = DisplayWidth(dpy, DefaultScreen(dpy));
    const int sh = DisplayHeight(dpy, DefaultScreen(dpy));
    int x = std::clamp(in.x, 0, std::max(0, sw - 100));
    int y = std::clamp(in.y, 0, std::max(0, sh - 100));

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

} // namespace x11geo
