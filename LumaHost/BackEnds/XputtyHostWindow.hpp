
/*
 * XputtyHostWindow.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "IHostWindow.hpp"
#include "X11Geometry.hpp"

#include "xwidgets.h"

/****************************************************************
    XputtyHostWindow.hpp - the window of a CLAP/VST3 plugin GUI with libxputty.

    A top level window with one child, the container. The plugin makes
    its window a child of the container. Like the window of the LV2
    Xputty backend, without the preset bar.
****************************************************************/

class XputtyHostWindow : public IHostWindow {
public:
    explicit XputtyHostWindow(Xputty* app) : app_(app) {}
    ~XputtyHostWindow() override { destroy(); }

    bool create(int w, int h, const std::string& title) override {
        if (!app_ || window_) return false;
        width_ = w;
        height_ = h;
        window_ = create_window(app_, DefaultRootWindow(app_->dpy), 100, 100, w, h);
        window_->parent_struct = this;
        window_->flags |= HIDE_ON_DELETE;
        os_set_title(window_, title.c_str());
        if (owner_) x11geo::set_transient(app_->dpy, window_->widget, owner_);

        window_->func.configure_notify_callback = [](void* w_, void*) {
            Widget_t* w = (Widget_t*)w_;
            auto* self = static_cast<XputtyHostWindow*>(w->parent_struct);
            if (!self->window_) return;
            if (self->visible_) {                       // remember where the window is
                UiGeometry l;
                if (x11geo::query(self->app_->dpy, w->widget, l)) { self->geo_ = l; self->have_geo_ = true; }
            }
            Metrics_t metrics;
            os_get_window_metrics(w, &metrics);
            if (self->width_ != metrics.width || self->height_ != metrics.height) {
                self->width_ = metrics.width;
                self->height_ = metrics.height;
                if (self->container_)
                    XResizeWindow(self->app_->dpy, self->container_->widget, metrics.width, metrics.height);
                if (self->resize_cb_) self->resize_cb_(metrics.width, metrics.height);
            }
        };
        window_->func.unmap_notify_callback = [](void* w_, void*) {
            Widget_t* w = (Widget_t*)w_;
            auto* self = static_cast<XputtyHostWindow*>(w->parent_struct);
            if (!self->window_) return;
            self->visible_ = false;
            if (self->hidden_cb_) self->hidden_cb_();
        };
        window_->func.map_notify_callback = [](void* w_, void*) {
            Widget_t* w = (Widget_t*)w_;
            auto* self = static_cast<XputtyHostWindow*>(w->parent_struct);
            if (self->window_) self->visible_ = true;
        };

        container_ = create_widget(app_, window_, 0, 0, w, h);
        container_->parent_struct = this;
        container_->scale.gravity = NORTHWEST;
        XFlush(app_->dpy);
        return true;
    }

    unsigned long native() override { return container_ ? (unsigned long)container_->widget : 0; }

    void is_resizeable(bool v) {
        if (v) return;
        if (!window_ || !app_) return;
        XSizeHints hints;
        long supplied;
        if (XGetWMNormalHints(app_->dpy, window_->widget, &hints, &supplied)) {
            hints.flags = PMinSize | PMaxSize;
            hints.min_height = hints.max_height = height_;
            hints.min_width = hints.max_width = width_;
            XSetWMNormalHints(app_->dpy, window_->widget, &hints);
        }
    }

    void resize(int w, int h) override {
        if (!window_ || !app_) return;
        width_ = w;
        height_ = h;
        XLockDisplay(app_->dpy);
        XResizeWindow(app_->dpy, window_->widget, w, h);
        XResizeWindow(app_->dpy, container_->widget, w, h);
        XFlush(app_->dpy);
        XUnlockDisplay(app_->dpy);
    }

    void show() override {
        if (!window_ || !app_) return;
        XLockDisplay(app_->dpy);
        if (has_start_geo_) {
            x11geo::apply(app_->dpy, window_->widget, start_geo_);
            has_start_geo_ = false;
        }
        widget_show_all(window_);
        XFlush(app_->dpy);
        XUnlockDisplay(app_->dpy);
        visible_ = true;
    }

    void hide() override {
        if (!window_ || !app_) return;
        XLockDisplay(app_->dpy);
        widget_hide(window_);
        XFlush(app_->dpy);
        XUnlockDisplay(app_->dpy);
        visible_ = false;
    }

    bool visible() const override { return window_ && visible_; }

    void set_title(const std::string& title) override {
        if (window_) os_set_title(window_, title.c_str());
    }

    void set_transient_for(unsigned long owner) override {
        owner_ = owner;
        if (!window_ || !app_) return;
        XLockDisplay(app_->dpy);
        x11geo::set_transient(app_->dpy, window_->widget, owner_);
        XFlush(app_->dpy);
        XUnlockDisplay(app_->dpy);
    }

    void set_start_geometry(const UiGeometry& g) override {
        start_geo_ = g; has_start_geo_ = true;
        geo_ = g; have_geo_ = true;
    }

    bool get_geometry(UiGeometry& g) const override {
        if (window_ && app_ && visible_) {
            UiGeometry l;
            XLockDisplay(app_->dpy);
            bool ok = x11geo::query(app_->dpy, window_->widget, l);
            XUnlockDisplay(app_->dpy);
            if (ok) { g = l; return true; }
        }
        if (!have_geo_) return false;
        g = geo_;
        return true;
    }

    void set_resize_callback(std::function<void(int, int)> cb) override { resize_cb_ = std::move(cb); }
    void set_hidden_callback(std::function<void()> cb) override { hidden_cb_ = std::move(cb); }

    void destroy() override {
        if (!window_ || !app_) return;
        Widget_t* w = window_;
        window_ = nullptr;                    // the callbacks of the window stop here
        container_ = nullptr;
        destroy_widget(w, app_);
        XFlush(app_->dpy);
    }

private:
    Xputty* app_ = nullptr;
    Widget_t* window_ = nullptr;
    Widget_t* container_ = nullptr;
    bool visible_ = false;
    unsigned long owner_ = 0;
    int width_ = 0, height_ = 0;
    UiGeometry start_geo_, geo_;
    bool has_start_geo_ = false, have_geo_ = false;
    std::function<void(int, int)> resize_cb_;
    std::function<void()> hidden_cb_;
};
