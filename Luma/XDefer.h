
/*
 * XDefer.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <functional>

#include "xwidgets.h"

/****************************************************************
    XDefer.h - run a function from the event loop, after the
        current callback has returned. For things which destroy
        the window the callback belongs to.

        Call it from the X thread. It sends a ClientMessage to a
        window made for this, which is never shown.
****************************************************************/

inline void x_defer(Xputty* app, std::function<void()> fn) {
    Widget_t* w = create_window(app, DefaultRootWindow(app->dpy), 0, 0, 1, 1);
    w->parent_struct = new std::function<void()>(std::move(fn));
    w->event_callback = [](void* w_, void* ev, Xputty* main, void*) {
        XEvent* e = static_cast<XEvent*>(ev);
        Widget_t* w = static_cast<Widget_t*>(w_);
        // embedded loops pass every ClientMessage to their first window as well
        if (e->type != ClientMessage || e->xclient.window != w->widget) return;
        auto* f = static_cast<std::function<void()>*>(w->parent_struct);
        std::function<void()> run = std::move(*f);
        delete f;
        destroy_widget(w, main);
        run();
    };
    XEvent e = {};
    e.xclient.type = ClientMessage;
    e.xclient.window = w->widget;
    e.xclient.message_type = XInternAtom(app->dpy, "LUMA_DEFER", False);
    e.xclient.format = 32;
    // not 0: libxputty takes that for WM_DELETE_WINDOW while this atom doesn't exist
    e.xclient.data.l[0] = (long)e.xclient.message_type;
    XSendEvent(app->dpy, w->widget, False, NoEventMask, &e);
    XFlush(app->dpy);
}
