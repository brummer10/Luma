
/*
 * X11HostWindow.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <mutex>

#include "IHostWindow.hpp"
#include "X11Geometry.hpp"

/****************************************************************
    X11HostWindow.hpp - the window of a CLAP/VST3 plugin GUI, plain Xlib.

    A top level window with one child, the container. The plugin makes
    its window a child of the container. The window has its own display
    connection, the host reads its events with pump() in the UI thread.
    The mutex allows the other calls from other threads; the callbacks
    are called without it.
****************************************************************/

class X11HostWindow : public IHostWindow {
public:
    X11HostWindow() = default;
    ~X11HostWindow() override { destroy(); }

    X11HostWindow(const X11HostWindow&) = delete;
    X11HostWindow& operator=(const X11HostWindow&) = delete;

    bool create(int w, int h, const std::string& title) override {
        std::lock_guard<std::mutex> l(mtx_);
        if (dpy_) return false;
        dpy_ = XOpenDisplay(nullptr);
        if (!dpy_) return false;
        width_ = w;
        height_ = h;

        XSetWindowAttributes attr{};
        attr.background_pixel = BlackPixel(dpy_, DefaultScreen(dpy_));
        attr.event_mask = StructureNotifyMask;
        window_ = XCreateWindow(dpy_, DefaultRootWindow(dpy_), 100, 100, w, h, 0,
                                CopyFromParent, InputOutput, CopyFromParent,
                                CWBackPixel | CWEventMask, &attr);
        attr.event_mask = 0;
        container_ = XCreateWindow(dpy_, window_, 0, 0, w, h, 0,
                                   CopyFromParent, InputOutput, CopyFromParent,
                                   CWBackPixel | CWEventMask, &attr);

        wm_protocols_ = XInternAtom(dpy_, "WM_PROTOCOLS", False);
        wm_delete_ = XInternAtom(dpy_, "WM_DELETE_WINDOW", False);
        XSetWMProtocols(dpy_, window_, &wm_delete_, 1);

        char name[] = "luma";
        char cls[] = "Luma";
        XClassHint ch{name, cls};
        XSetClassHint(dpy_, window_, &ch);

        store_title(title);
        if (owner_) x11geo::set_transient(dpy_, window_, owner_);
        // the plugin uses its own connection: the windows have to exist on the server
        XSync(dpy_, False);
        return true;
    }

    unsigned long native() override { return (unsigned long)container_; }

    void resize(int w, int h) override {
        std::lock_guard<std::mutex> l(mtx_);
        if (!dpy_ || w < 1 || h < 1) return;
        width_ = w;
        height_ = h;
        if (fixed_) set_size_hints();      // else the window manager refuses the new size
        XResizeWindow(dpy_, window_, w, h);
        XResizeWindow(dpy_, container_, w, h);
        XSync(dpy_, False);
    }

    void is_resizeable(bool v) override {
        std::lock_guard<std::mutex> l(mtx_);
        if (!dpy_ || fixed_ == !v) return;
        fixed_ = !v;
        set_size_hints();
        XFlush(dpy_);
    }

    void show() override {
        std::lock_guard<std::mutex> l(mtx_);
        if (!dpy_) return;
        if (has_start_geo_) {
            x11geo::apply(dpy_, window_, start_geo_);
            has_start_geo_ = false;
        }
        XMapWindow(dpy_, container_);
        XMapRaised(dpy_, window_);
        XFlush(dpy_);
        visible_ = true;
    }

    void hide() override {
        std::lock_guard<std::mutex> l(mtx_);
        hide_locked();
    }

    bool visible() const override {
        std::lock_guard<std::mutex> l(mtx_);
        return visible_;
    }

    void set_title(const std::string& title) override {
        std::lock_guard<std::mutex> l(mtx_);
        if (!dpy_) return;
        store_title(title);
        XFlush(dpy_);
    }

    void set_transient_for(unsigned long owner) override {
        std::lock_guard<std::mutex> l(mtx_);
        owner_ = owner;
        if (!dpy_) return;
        x11geo::set_transient(dpy_, window_, owner_);
        XFlush(dpy_);
    }

    void set_start_geometry(const UiGeometry& g) override {
        std::lock_guard<std::mutex> l(mtx_);
        start_geo_ = g; has_start_geo_ = true;
        geo_ = g; have_geo_ = true;
    }

    bool get_geometry(UiGeometry& g) const override {
        std::lock_guard<std::mutex> l(mtx_);
        if (dpy_ && visible_) {
            UiGeometry now;
            if (x11geo::query(dpy_, window_, now)) { g = now; return true; }
        }
        if (!have_geo_) return false;
        g = geo_;
        return true;
    }

    void set_resize_callback(std::function<void(int, int)> cb) override { resize_cb_ = std::move(cb); }
    void set_hidden_callback(std::function<void()> cb) override { hidden_cb_ = std::move(cb); }

    // read the events, in the UI thread
    void pump() override {
        bool resized = false, closed = false;
        int w = 0, h = 0;
        {
            std::lock_guard<std::mutex> l(mtx_);
            if (!dpy_) return;
            while (XPending(dpy_) > 0) {
                XEvent ev;
                XNextEvent(dpy_, &ev);
                if (ev.xany.window != window_) continue;
                if (ev.type == ClientMessage) {
                    if (ev.xclient.message_type == wm_protocols_ &&
                            (Atom)ev.xclient.data.l[0] == wm_delete_) {
                        hide_locked();
                        closed = true;
                    }
                } else if (ev.type == ConfigureNotify) {
                    if (visible_) {                   // remember where the window is
                        UiGeometry now;
                        if (x11geo::query(dpy_, window_, now)) { geo_ = now; have_geo_ = true; }
                    }
                    if (ev.xconfigure.width != width_ || ev.xconfigure.height != height_) {
                        width_ = ev.xconfigure.width;
                        height_ = ev.xconfigure.height;
                        XResizeWindow(dpy_, container_, width_, height_);
                        resized = true;
                        w = width_;
                        h = height_;
                    }
                }
            }
            XFlush(dpy_);
        }
        if (resized && resize_cb_) resize_cb_(w, h);
        if (closed && hidden_cb_) hidden_cb_();
    }

    void destroy() override {
        std::lock_guard<std::mutex> l(mtx_);
        if (!dpy_) return;
        XDestroyWindow(dpy_, window_);       // the container goes with it
        XCloseDisplay(dpy_);
        dpy_ = nullptr;
        window_ = container_ = 0;
        visible_ = false;
    }

private:
    void hide_locked() {
        if (!dpy_) return;
        // withdraw: also an iconified window goes away
        XWithdrawWindow(dpy_, window_, DefaultScreen(dpy_));
        XFlush(dpy_);
        visible_ = false;
    }

    void store_title(const std::string& title) {
        XStoreName(dpy_, window_, title.c_str());
        XChangeProperty(dpy_, window_, XInternAtom(dpy_, "_NET_WM_NAME", False),
                        XInternAtom(dpy_, "UTF8_STRING", False), 8, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(title.c_str()), (int)title.size());
    }

    // min = max = the size now for a fixed window, neither of them else
    void set_size_hints() {
        XSizeHints hints{};
        long supplied = 0;
        if (!XGetWMNormalHints(dpy_, window_, &hints, &supplied)) hints = XSizeHints{};
        hints.flags &= ~(PMinSize | PMaxSize);
        if (fixed_) {
            hints.flags |= PMinSize | PMaxSize;
            hints.min_width = hints.max_width = width_;
            hints.min_height = hints.max_height = height_;
        }
        XSetWMNormalHints(dpy_, window_, &hints);
    }

    mutable std::mutex mtx_;
    Display* dpy_ = nullptr;
    Window window_ = 0;
    Window container_ = 0;
    Atom wm_protocols_ = 0, wm_delete_ = 0;
    bool visible_ = false;
    bool fixed_ = false;
    unsigned long owner_ = 0;
    int width_ = 0, height_ = 0;
    UiGeometry start_geo_, geo_;
    bool has_start_geo_ = false, have_geo_ = false;
    std::function<void(int, int)> resize_cb_;
    std::function<void()> hidden_cb_;
};
