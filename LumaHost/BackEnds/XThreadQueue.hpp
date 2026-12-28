
/*
 * XThreadQueue.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <functional>
#include <mutex>
#include <vector>

#include "xwidgets.h"

/****************************************************************
    XThreadQueue.hpp - widgets are changed in the X thread only.

        Another thread must not do it with XLockDisplay(): it then
        holds the display and wants the lock of cairo, while the X
        thread holds the one of cairo (it is drawing) and wants the
        display. Instead post() the change here, a ClientMessage
        wakes the event loop, which runs it.
****************************************************************/

class XThreadQueue {
public:
    ~XThreadQueue() { close(); }

    void open(Xputty* app) {
        std::lock_guard<std::mutex> l(m_);
        if (w_) return;
        app_ = app;
        w_ = create_window(app, DefaultRootWindow(app->dpy), 0, 0, 1, 1);     // never shown
        w_->parent_struct = this;
        w_->event_callback = &XThreadQueue::event;
    }

    // any thread
    void post(std::function<void()> fn) {
        std::lock_guard<std::mutex> l(m_);
        if (!w_) return;
        const bool wake = queue_.empty();
        queue_.push_back(std::move(fn));
        if (!wake) return;
        XEvent e = {};
        e.xclient.type = ClientMessage;
        e.xclient.window = w_->widget;
        e.xclient.message_type = XInternAtom(app_->dpy, "LUMA_QUEUE", False);
        e.xclient.format = 32;
        // not 0: libxputty would take that for WM_DELETE_WINDOW while this atom doesn't exist
        e.xclient.data.l[0] = (long)e.xclient.message_type;
        XSendEvent(app_->dpy, w_->widget, False, NoEventMask, &e);
        XFlush(app_->dpy);
    }

    // waits for a running change, drops the waiting ones
    void close() {
        std::lock_guard<std::mutex> l(m_);
        queue_.clear();
        if (!w_) return;
        destroy_widget(w_, app_);
        w_ = nullptr;
    }

private:
    static void event(void* w_, void* ev, Xputty*, void*) {
        Widget_t* w = static_cast<Widget_t*>(w_);
        XEvent* e = static_cast<XEvent*>(ev);
        // embedded loops pass every ClientMessage to their first window as well
        if (e->type != ClientMessage || e->xclient.window != w->widget) return;
        auto* self = static_cast<XThreadQueue*>(w->parent_struct);
        std::lock_guard<std::mutex> l(self->m_);
        for (auto& fn : self->queue_) fn();
        self->queue_.clear();
    }

    Xputty* app_ = nullptr;
    Widget_t* w_ = nullptr;
    std::mutex m_;
    std::vector<std::function<void()>> queue_;
};
