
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

#include <algorithm>
#include <string>
#include <vector>

/****************************************************************
    XputtyHostWindow.hpp - the window of a CLAP/VST3 plugin GUI with libxputty.

    A top level window with a container. The plugin makes its window a
    child of the container. With a parameter window attached there is a
    header bar above it. All sizes (and the saved geometry) are those of
    the container, without the header.
****************************************************************/

class XputtyHostWindow : public IHostWindow {
public:
    static constexpr int HEADER = 32;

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
        title_ = title;
        if (owner_) x11geo::set_transient(app_->dpy, window_->widget, owner_);

        window_->func.configure_notify_callback = [](void* w_, void*) {
            Widget_t* w = (Widget_t*)w_;
            auto* self = static_cast<XputtyHostWindow*>(w->parent_struct);
            if (!self->window_) return;
            if (self->visible_) {                       // remember where the window is
                UiGeometry l;
                if (x11geo::query(self->app_->dpy, w->widget, l)) {
                    l.h -= self->head_;
                    self->geo_ = l; self->have_geo_ = true;
                }
            }
            Metrics_t metrics;
            os_get_window_metrics(w, &metrics);
            const int ch = std::max<int>(1, metrics.height - self->head_);
            if (self->width_ != metrics.width || self->height_ != ch) {
                self->width_ = metrics.width;
                self->height_ = ch;
                if (self->header_)
                    XResizeWindow(self->app_->dpy, self->header_->widget, metrics.width, HEADER);
                if (self->container_)
                    XResizeWindow(self->app_->dpy, self->container_->widget, metrics.width, ch);
                if (self->resize_cb_) self->resize_cb_(metrics.width, ch);
            }
        };
        window_->func.unmap_notify_callback = [](void* w_, void*) {
            Widget_t* w = (Widget_t*)w_;
            auto* self = static_cast<XputtyHostWindow*>(w->parent_struct);
            if (!self->window_) return;
            self->visible_ = false;
            if (self->params_) self->params_->hide();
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
        XSync(app_->dpy, False);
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
            hints.min_height = hints.max_height = height_ + head_;
            hints.min_width = hints.max_width = width_;
            XSetWMNormalHints(app_->dpy, window_->widget, &hints);
        }
    }

    void resize(int w, int h) override {
        if (!window_ || !app_) return;
        width_ = w;
        height_ = h;
        XLockDisplay(app_->dpy);
        XResizeWindow(app_->dpy, window_->widget, w, h + head_);
        if (header_) XResizeWindow(app_->dpy, header_->widget, w, HEADER);
        XResizeWindow(app_->dpy, container_->widget, w, h);
        XFlush(app_->dpy);
        XUnlockDisplay(app_->dpy);
    }

    void show() override {
        if (!window_ || !app_) return;
        XLockDisplay(app_->dpy);
        if (has_start_geo_) {
            UiGeometry g = start_geo_;
            if (g.h > 0) g.h += head_;
            x11geo::apply(app_->dpy, window_->widget, g);
            has_start_geo_ = false;
        } else if (!visible_ && have_geo_) {
            x11geo::restore_position(app_->dpy, window_->widget, geo_);
        }
        widget_show_all(window_);
        XFlush(app_->dpy);
        XUnlockDisplay(app_->dpy);
        visible_ = true;
    }

    void hide() override {
        if (!window_ || !app_) return;
        if (params_) params_->hide();
        XLockDisplay(app_->dpy);
        UiGeometry l;                               // where to show it again
        if (visible_ && x11geo::query(app_->dpy, window_->widget, l)) {
            l.h -= head_;
            geo_ = l; have_geo_ = true;
        }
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
            if (ok) { l.h -= head_; g = l; return true; }
        }
        if (!have_geo_) return false;
        g = geo_;
        return true;
    }

    void attach_param_window(std::unique_ptr<IHostWindow> p) override {
        if (!p || !window_ || params_) return;
        const int h = p->preferred_height();
        if (!p->create(PARAM_W, h > 0 ? h : PARAM_H, title_ + " - Parameters")) return;
        params_ = std::move(p);
        params_->set_transient_for((unsigned long)window_->widget);
        add_header();
        Widget_t* b = header_button("Parameters", PARAM_X, 100);
        b->func.value_changed_callback = [](void* w_, void*) {
            Widget_t* w = (Widget_t*)w_;
            auto* self = static_cast<XputtyHostWindow*>(w->parent_struct);
            if (!(w->flags & HAS_POINTER) || adj_get_value(w->adj) || !self->params_) return;
            if (self->params_->visible()) self->params_->hide();
            else self->params_->show();
        };
    }

    void set_layouts(const std::vector<std::string>& layouts, const std::string& current,
                     std::function<void(const std::string&)> on_select) override {
        if (!window_ || io_menu_ || layouts.size() < 2) return;
        layouts_ = layouts;
        current_layout_ = current;
        on_layout_ = std::move(on_select);
        io_label_ = "I/O " + current;
        // libxputty keeps the pointers, the strings live in this object
        io_items_.clear();
        for (const auto& l : layouts_) {
            const size_t s = l.find('/');
            std::string t = s == std::string::npos ? l
                          : l.substr(0, s) + " in / " + l.substr(s + 1) + " out";
            io_items_.push_back((l == current ? "> " : "   ") + t);
        }
        add_header();
        // beside the button of the parameters, when there is one
        Widget_t* b = header_button(io_label_.c_str(), params_ ? PARAM_X + 106 : PARAM_X, 80);
        io_menu_ = create_menu(b, 25);
        for (const auto& t : io_items_) menu_add_item(io_menu_, t.c_str());
        io_menu_->parent_struct = this;
        io_menu_->func.button_release_callback = [](void* w_, void* item, void*) {
            auto* self = static_cast<XputtyHostWindow*>(((Widget_t*)w_)->parent_struct);
            const int i = item ? *(int*)item : -1;
            if (i < 0 || i >= (int)self->layouts_.size() || !self->on_layout_) return;
            if (self->layouts_[i] != self->current_layout_) self->on_layout_(self->layouts_[i]);
        };
        b->func.value_changed_callback = [](void* w_, void*) {
            Widget_t* w = (Widget_t*)w_;
            auto* self = static_cast<XputtyHostWindow*>(w->parent_struct);
            if (!(w->flags & HAS_POINTER) || adj_get_value(w->adj)) return;
            pop_menu_show(w, self->io_menu_, (int)self->layouts_.size(), true);
        };
    }

    void pump() override {
        if (params_) params_->pump();
    }

    void set_resize_callback(std::function<void(int, int)> cb) override { resize_cb_ = std::move(cb); }
    void set_hidden_callback(std::function<void()> cb) override { hidden_cb_ = std::move(cb); }

    void destroy() override {
        if (!window_ || !app_) return;
        if (params_) { params_->destroy(); params_.reset(); }
        Widget_t* w = window_;
        window_ = nullptr;                    // the callbacks of the window stop here
        container_ = nullptr;
        header_ = nullptr;
        io_menu_ = nullptr;
        head_ = 0;
        destroy_widget(w, app_);
        XFlush(app_->dpy);
    }

protected:
    Xputty* app_ = nullptr;
    Widget_t* container_ = nullptr;

private:
    static constexpr int PARAM_W = 560, PARAM_H = 600;

    // the bar above the container, the window gets higher by it
    void add_header() {
        if (head_) return;
        head_ = HEADER;
        XResizeWindow(app_->dpy, window_->widget, width_, height_ + head_);
        XMoveWindow(app_->dpy, container_->widget, 0, head_);
        header_ = create_widget(app_, window_, 0, 0, width_, HEADER);
        header_->parent_struct = this;
        header_->scale.gravity = NONE;
        header_->func.expose_callback = [](void* w_, void*) {
            Widget_t* w = (Widget_t*)w_;
            cairo_set_source_rgb(w->crb, 0.145, 0.153, 0.169);
            cairo_paint(w->crb);
        };
        XFlush(app_->dpy);
    }

    Widget_t* header_button(const char* label, int x, int w) {
        Widget_t* b = add_button(header_, label, x, 3, w, HEADER - 6);
        b->parent_struct = this;
        b->scale.gravity = NONE;
        XMapWindow(app_->dpy, b->widget);
        XFlush(app_->dpy);
        return b;
    }

    static constexpr int PARAM_X = 6;

    Widget_t* window_ = nullptr;
    Widget_t* header_ = nullptr;
    Widget_t* io_menu_ = nullptr;
    std::vector<std::string> layouts_, io_items_;
    std::string current_layout_, io_label_;
    std::function<void(const std::string&)> on_layout_;
    std::unique_ptr<IHostWindow> params_;   // the list of the parameters, when attached
    std::string title_;
    int head_ = 0;                          // height of the header, 0: none
    bool visible_ = false;
    unsigned long owner_ = 0;
    int width_ = 0, height_ = 0;
    UiGeometry start_geo_, geo_;
    bool has_start_geo_ = false, have_geo_ = false;
    std::function<void(int, int)> resize_cb_;
    std::function<void()> hidden_cb_;
};
