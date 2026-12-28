
/*
 * X11UiBackend.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "IUiBackend.hpp"
#include "X11Geometry.hpp"
#include "IHostUiBridge.hpp"

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <cstring>
#include <functional>

/****************************************************************
    X11UiBackend.hpp - this is the X11 UI backend for Luma LV2 host

****************************************************************/

class X11UiBackend : public IUiBackend {
public:
    X11UiBackend();
    ~X11UiBackend() override;

    void attach_bridge(IHostUiBridge* b) override;

    // LV2 UI type we support
    const char* lv2_ui_uri() const override;

    // window lifecycle
    bool create_ui(int w, int h) override;
    void close_window() override;
    void embed_native(void* child) override;
    void resize(int w, int h) override;
    void finalize_window(const char* title) override;
    void set_close_callback(std::function<void()> cb) override;
    void set_preset_name(const std::string pname) override;

    // event loop
    void poll_events() override;

    // native handles
    void* native_window() override {return (void*)window_; }
    void set_exit_on_close(bool v) override { exit_on_close = v; }

    void set_transient_for(unsigned long owner) override {
        owner_ = owner;
        if (!display_ || !window_) return;
        XLockDisplay(display_);
        x11geo::set_transient(display_, window_, owner_);
        XFlush(display_);
        XUnlockDisplay(display_);
    }

    bool set_window_visible(bool v) override {
        if (!display_ || !window_) return false;
        XLockDisplay(display_);
        if (!v && visible_) {                       // remember where the window was
            UiGeometry l;
            if (x11geo::query(display_, window_, l)) { geo_ = l; have_geo_ = true; }
        }
        if (v) {
            if (!visible_ && have_geo_) x11geo::restore_position(display_, window_, geo_);
            XMapWindow(display_, window_);
        } else XUnmapWindow(display_, window_);
        XFlush(display_);
        XUnlockDisplay(display_);
        visible_ = v;
        return true;
    }
    int window_state() const override { return window_ ? (visible_ ? 1 : 0) : -1; }
    void set_start_hidden(bool h) override { start_hidden_ = h; if (h) visible_ = false; }
    void set_start_geometry(const UiGeometry& g) override {
        start_geo_ = g; has_start_geo_ = true; geo_ = g; have_geo_ = true;
    }
    bool get_geometry(UiGeometry& g) const override {
        if (display_ && window_ && visible_) {
            UiGeometry l;
            XLockDisplay(display_);
            bool ok = x11geo::query(display_, window_, l);
            XUnlockDisplay(display_);
            if (ok) { g = l; return true; }
        }
        if (!have_geo_) return false;
        g = geo_;
        return true;
    }

    void patch_set(const std::string, float) override {}
    void patch_set(const std::string, int) override {}
    void patch_set(const std::string, bool) override {}
    void patch_set(const std::string, const char*) override {}
    void control_set(uint32_t, float) override {}

private:
    static void set_xdnd_proxy(Display* dpy, Window plugin_window);
    std::function<void()> close_cb_;
    Atom wm_delete_ = None;
    Atom wm_protocols = None;
    Display* display_ = nullptr;
    Window window_ = 0;
    bool visible_ = true;
    unsigned long owner_ = 0;
    bool start_hidden_ = false;
    bool exit_on_close = false;
    UiGeometry start_geo_, geo_;       // geo_: last known while the window is visible
    bool has_start_geo_ = false, have_geo_ = false;
    Window plugin_window = 0;
    IHostUiBridge* bridge = nullptr;
    int idle_counter = 0;
    bool resize_enabled = false;
    int width_ = 0;
    int height_ = 0;
};

