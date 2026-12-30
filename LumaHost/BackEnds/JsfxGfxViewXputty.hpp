
/*
 * JsfxGfxViewXputty.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>

// before xwidgets.h, which defines min() and max() as macros
#include "JsfxGfxView.hpp"

#include "xwidgets.h"

/****************************************************************
    JsfxGfxViewXputty - @gfx in a libxputty widget, the menu in
    libxputty popup windows with the colors of the application.

    Two threads: @gfx runs in the thread of the host, the callbacks
    in the thread of libxputty. Events go through a queue, frames
    through a second buffer. Menus are opened, driven and closed by
    the callbacks while the host thread waits for the choice.

    The menu is not the one of libxputty, as gfx_showmenu() needs
    separators, disabled entries and nested submenus.
****************************************************************/

class JsfxGfxViewXputty : public JsfxGfxView {
public:
    explicit JsfxGfxViewXputty(Xputty* app) : app_(app) {}
    ~JsfxGfxViewXputty() override { close(); }

protected:
    bool create_view(unsigned long parent, int w, int h) override {
        if (!app_ || !app_->dpy) return false;
        Lock l(mutex());
        dpy_ = app_->dpy;
        view_ = create_window(app_, (Window)parent, 0, 0, w, h);
        if (!view_) return false;
        view_->parent_struct = this;
        view_->scale.gravity = NONE;
        XSelectInput(dpy_, view_->widget, StructureNotifyMask | ExposureMask | ButtonPressMask |
                     ButtonReleaseMask | PointerMotionMask | EnterWindowMask | LeaveWindowMask |
                     KeyPressMask | KeyReleaseMask | FocusChangeMask);
        view_->func.expose_callback = &JsfxGfxViewXputty::draw_view;
        view_->func.button_press_callback = &JsfxGfxViewXputty::on_button;
        view_->func.button_release_callback = &JsfxGfxViewXputty::on_button;
        // libxputty keeps a quick second release for a double click
        view_->func.double_click_callback = &JsfxGfxViewXputty::on_button;
        view_->func.motion_callback = &JsfxGfxViewXputty::on_motion;
        view_->func.key_press_callback = &JsfxGfxViewXputty::on_key;
        view_->func.key_release_callback = &JsfxGfxViewXputty::on_key;
        view_->func.enter_callback = [](void* w_, void*) { push_crossing(w_, EnterNotify); };
        view_->func.leave_callback = [](void* w_, void*) { push_crossing(w_, LeaveNotify); };
        front_.assign((size_t)w * h * 4, 0);
        front_w_ = w;
        front_h_ = h;
        XResizeWindow(dpy_, view_->widget, w, h);   // pixels, whatever the DPI scale is
        XMapWindow(dpy_, view_->widget);
        XFlush(dpy_);
        return true;
    }

    void destroy_view() override {
        Lock l(mutex());
        close_menu(0);
        if (view_) {
            view_->parent_struct = nullptr;
            destroy_widget(view_, app_);
            view_ = nullptr;
        }
        for (auto& c : cursors_) XFreeCursor(dpy_, c.second);
        cursors_.clear();
        cursor_ = XC_left_ptr;
        incoming_.clear();
        XFlush(dpy_);
        dpy_ = nullptr;
    }

    void resize_view(int w, int h) override {
        Lock l(mutex());
        XResizeWindow(dpy_, view_->widget, w, h);
    }

    void collect(std::deque<XEvent>& q) override {
        Lock l(mutex());
        q.insert(q.end(), incoming_.begin(), incoming_.end());
        incoming_.clear();
        Window f = 0;
        int revert = 0;
        XGetInputFocus(dpy_, &f, &revert);
        focus_ = f == view_->widget;
    }

    void present() override {
        Lock l(mutex());
        front_ = pixels_;
        front_w_ = w_;
        front_h_ = h_;
        expose_widget(view_);
    }

    void flush() override { XFlush(dpy_); }

    void set_shape(unsigned int shape) override {
        if (shape == cursor_) return;
        cursor_ = shape;
        auto it = cursors_.find(shape);
        if (it == cursors_.end()) it = cursors_.emplace(shape, XCreateFontCursor(dpy_, shape)).first;
        XDefineCursor(dpy_, view_->widget, it->second);
    }

    void focus_view(Time time) override { XSetInputFocus(dpy_, view_->widget, RevertToParent, time); }

    int run_menu(const std::vector<Item>& items, int x, int y) override {
        using clock = std::chrono::steady_clock;
        std::unique_lock<std::recursive_mutex> l(mutex());
        int rx = 0, ry = 0;
        Window child;
        XTranslateCoordinates(dpy_, view_->widget, DefaultRootWindow(dpy_), x, y, &rx, &ry, &child);
        request_ = &items;
        // beside the pointer: the release of the opening click selects nothing
        request_x_ = rx + 2;
        request_y_ = ry + 2;
        result_ = 0;
        done_ = false;
        beat_ = clock::now();
        expose_widget(view_);              // the libxputty thread opens the menu
        XFlush(dpy_);
        while (!done_ && !(abort_ && abort_())) {
            changed_.wait_for(l, std::chrono::milliseconds(50));
            // The libxputty thread must answer. It can not when it waits for
            // this thread itself, then the menu is given up.
            expose_widget(popups_.empty() ? view_ : popups_.front().widget);
            XFlush(dpy_);
            if (clock::now() - beat_ > std::chrono::seconds(2)) break;
        }
        request_ = nullptr;
        close_menu(0);
        XFlush(dpy_);
        return result_;
    }

private:
    using Lock = std::lock_guard<std::recursive_mutex>;
    static constexpr int ROW = 24, PAD = 4, MARK = 22, ARROW = 24;

    struct Popup {
        Widget_t* widget = nullptr;
        int x = 0, y = 0, w = 0, h = 0, hover = -1, scroll = 0;
        const std::vector<Item>* items = nullptr;
    };

    // one for all views: it guards the step from a widget to its view
    static std::recursive_mutex& mutex() { static std::recursive_mutex m; return m; }
    // only with the mutex held
    static JsfxGfxViewXputty* self(void* w_) {
        return static_cast<JsfxGfxViewXputty*>(((Widget_t*)w_)->parent_struct);
    }

    /************************************************************
        callbacks of the view, libxputty thread
    ************************************************************/

    static void draw_view(void* w_, void*) {
        Lock l(mutex());
        auto* s = self(w_);
        if (!s) return;
        Widget_t* w = (Widget_t*)w_;
        cairo_surface_t* img = cairo_image_surface_create_for_data(s->front_.data(),
                CAIRO_FORMAT_RGB24, s->front_w_, s->front_h_, s->front_w_ * 4);
        cairo_set_source_surface(w->crb, img, 0, 0);
        cairo_paint(w->crb);
        cairo_set_source_rgb(w->crb, 0, 0, 0);     // let go of the image
        cairo_surface_destroy(img);
        s->answer();
    }

    static void push(void* w_, const XEvent& ev) {
        Lock l(mutex());
        auto* s = self(w_);
        if (s && s->incoming_.size() < 1024) s->incoming_.push_back(ev);
    }

    static void on_button(void* w_, void* event, void*) {
        XEvent ev;
        ev.xbutton = *(XButtonEvent*)event;
        if (ev.xbutton.button >= 4 && ev.xbutton.button <= 7) {
            // libxputty handles the press of the wheel itself, take the release
            if (ev.type != ButtonRelease) return;
            ev.type = ButtonPress;
        }
        push(w_, ev);
    }

    static void on_motion(void* w_, void* event, void*) {
        XEvent ev;
        ev.xmotion = *(XMotionEvent*)event;
        push(w_, ev);
    }

    static void on_key(void* w_, void* event, void*) {
        XEvent ev;
        ev.xkey = *(XKeyEvent*)event;
        push(w_, ev);
    }

    static void push_crossing(void* w_, int type) {
        XEvent ev;
        std::memset(&ev, 0, sizeof(ev));
        ev.type = type;
        push(w_, ev);
    }

    /************************************************************
        the menu, libxputty thread (close_menu: both, locked)
    ************************************************************/

    // the libxputty thread is alive; open the menu when one waits
    void answer() {
        beat_ = std::chrono::steady_clock::now();
        if (!request_ || done_ || !popups_.empty()) return;
        add_popup(*request_, request_x_, request_y_);
        const Window grab = popups_.front().widget->widget;
        XSync(dpy_, False);
        if (XGrabPointer(dpy_, grab, False, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                         GrabModeAsync, GrabModeAsync, None, None, CurrentTime) != GrabSuccess) {
            finish(0);
            return;
        }
        XGrabKeyboard(dpy_, grab, False, GrabModeAsync, GrabModeAsync, CurrentTime);
        cancel_ = false;
    }

    int px(int v) const { return (int)(v * app_->hdpi); }
    int item_height(const Item& i) const { return px(i.separator ? 9 : ROW); }

    int full_height(const std::vector<Item>& items) const {
        int h = 2 * px(PAD);
        for (const Item& i : items) h += item_height(i);
        return h;
    }

    void add_popup(const std::vector<Item>& items, int x, int y) {
        const Window root = DefaultRootWindow(dpy_);
        Popup p;
        p.items = &items;
        p.widget = create_window(app_, root, 0, 0, 10, 10);
        Widget_t* w = p.widget;
        cairo_set_font_size(w->crb, app_->normal_font * app_->hdpi);
        double text = px(80);
        for (const Item& i : items) {
            cairo_text_extents_t e;
            cairo_text_extents(w->crb, i.name.c_str(), &e);
            text = (std::max<double>)(text, e.x_advance);
        }
        const int screen = DefaultScreen(dpy_);
        const int sw = DisplayWidth(dpy_, screen), sh = DisplayHeight(dpy_, screen);
        p.w = (std::min<int>)(sw, (int)text + px(MARK + ARROW));
        p.h = (std::min<int>)(sh, full_height(items));
        p.x = (std::max<int>)(0, (std::min<int>)(x, sw - p.w));
        p.y = (std::max<int>)(0, (std::min<int>)(y, sh - p.h));
        w->parent_struct = this;
        w->flags |= IS_POPUP;
        w->scale.gravity = NONE;
        os_set_window_attrb(w);
        os_set_transient_for_hint(view_, w);
        w->func.expose_callback = &JsfxGfxViewXputty::draw_popup;
        w->func.button_press_callback = &JsfxGfxViewXputty::menu_press;
        w->func.button_release_callback = &JsfxGfxViewXputty::menu_release;
        w->func.double_click_callback = &JsfxGfxViewXputty::menu_release;
        w->func.motion_callback = &JsfxGfxViewXputty::menu_motion;
        w->func.key_press_callback = &JsfxGfxViewXputty::menu_key;
        XMoveResizeWindow(dpy_, w->widget, p.x, p.y, p.w, p.h);
        XMapRaised(dpy_, w->widget);
        popups_.push_back(p);
    }

    // close the popups from level on
    void close_menu(size_t level) {
        if (level == 0 && !popups_.empty()) {
            XUngrabKeyboard(dpy_, CurrentTime);
            XUngrabPointer(dpy_, CurrentTime);
        }
        while (popups_.size() > level) {
            Widget_t* w = popups_.back().widget;
            popups_.pop_back();
            w->parent_struct = nullptr;
            destroy_widget(w, app_);
        }
    }

    void finish(int result) {
        result_ = result;
        done_ = true;
        close_menu(0);
        changed_.notify_all();
    }

    static void draw_popup(void* w_, void*) {
        Lock l(mutex());
        auto* s = self(w_);
        if (!s) return;
        s->answer();
        Widget_t* w = (Widget_t*)w_;
        for (const Popup& p : s->popups_)
            if (p.widget == w) s->draw(p);
    }

    void draw(const Popup& p) {
        Widget_t* w = p.widget;
        cairo_t* cr = w->crb;
        use_bg_color_scheme(w, NORMAL_);
        cairo_rectangle(cr, 0, 0, p.w, p.h);
        cairo_fill(cr);
        cairo_set_font_size(cr, app_->normal_font * app_->hdpi);
        int y = px(PAD) - p.scroll;
        for (size_t n = 0; n < p.items->size(); ++n) {
            const Item& i = (*p.items)[n];
            const int h = item_height(i);
            if (i.separator) {
                use_frame_color_scheme(w, NORMAL_);
                cairo_rectangle(cr, px(6), y + h / 2, p.w - px(12), 1);
                cairo_fill(cr);
            } else {
                const bool off = i.flags & ysfx_menu_item_disabled;
                const bool hot = (int)n == p.hover && !off;
                if (hot) {
                    use_base_color_scheme(w, PRELIGHT_);
                    cairo_rectangle(cr, 2, y, p.w - 4, h);
                    cairo_fill(cr);
                }
                if (off) use_text_color_scheme(w, INSENSITIVE_);
                else use_text_color_scheme(w, hot ? PRELIGHT_ : NORMAL_);
                if (i.flags & ysfx_menu_item_checked) {
                    cairo_arc(cr, px(MARK) / 2.0, y + h / 2.0, 3.5 * app_->hdpi, 0, 6.2832);
                    cairo_fill(cr);
                }
                cairo_move_to(cr, px(MARK), y + px(16));
                //cairo_show_text(cr, i.name.c_str());
                cairo_text_path(cr, i.name.c_str());
                cairo_fill(cr);
                if (i.submenu) {
                    cairo_move_to(cr, p.w - px(14), y + px(7));
                    cairo_line_to(cr, p.w - px(8), y + h / 2.0);
                    cairo_line_to(cr, p.w - px(14), y + h - px(7));
                    cairo_fill(cr);
                }
            }
            y += h;
        }
        use_frame_color_scheme(w, NORMAL_);
        cairo_set_line_width(cr, 1);
        cairo_rectangle(cr, 0.5, 0.5, p.w - 1, p.h - 1);
        cairo_stroke(cr);
    }

    // the popup and item under a position on the screen
    bool hit(int x, int y, int& level, int& item) const {
        for (int l = (int)popups_.size() - 1; l >= 0; --l) {
            const Popup& p = popups_[l];
            if (x < p.x || y < p.y || x >= p.x + p.w || y >= p.y + p.h) continue;
            level = l;
            item = -1;
            int top = p.y + px(PAD) - p.scroll;
            for (size_t n = 0; n < p.items->size(); ++n) {
                const int h = item_height((*p.items)[n]);
                if (y >= top && y < top + h) { item = (int)n; break; }
                top += h;
            }
            return true;
        }
        return false;
    }

    // the first popup has the grab, it gets all pointer and key events
    static void menu_motion(void* w_, void* event, void*) {
        Lock l(mutex());
        auto* s = self(w_);
        if (!s) return;
        XMotionEvent* e = (XMotionEvent*)event;
        int level = 0, item = -1;
        if (!s->hit(e->x_root, e->y_root, level, item) || s->popups_[level].hover == item) return;
        s->popups_[level].hover = item;
        s->close_menu(level + 1);
        expose_widget(s->popups_[level].widget);
        if (item < 0) return;
        const Item& i = (*s->popups_[level].items)[item];
        if (!i.submenu || (i.flags & ysfx_menu_item_disabled)) return;
        const Popup p = s->popups_[level];
        int top = p.y + s->px(PAD) - p.scroll;
        for (int n = 0; n < item; ++n) top += s->item_height((*p.items)[n]);
        s->add_popup(i.sub, p.x + p.w - 2, top - s->px(PAD));
    }

    static void menu_press(void* w_, void* event, void*) {
        Lock l(mutex());
        auto* s = self(w_);
        if (!s || s->popups_.empty()) return;
        XButtonEvent* e = (XButtonEvent*)event;
        int level = 0, item = -1;
        const bool inside = s->hit(e->x_root, e->y_root, level, item);
        s->cancel_ = !inside;           // closed by the release, outside
    }

    static void menu_release(void* w_, void* event, void*) {
        Lock l(mutex());
        auto* s = self(w_);
        if (!s || s->popups_.empty()) return;
        XButtonEvent* e = (XButtonEvent*)event;
        int level = 0, item = -1;
        const bool inside = s->hit(e->x_root, e->y_root, level, item);
        if (e->button == Button4 || e->button == Button5) {   // scroll a long menu
            if (!inside) return;
            Popup& p = s->popups_[level];
            const int most = s->full_height(*p.items) - p.h;
            p.scroll += e->button == Button4 ? -s->px(ROW) : s->px(ROW);
            p.scroll = (std::max<int>)(0, (std::min<int>)(p.scroll, most));
            s->hit(e->x_root, e->y_root, level, p.hover);     // another entry is there now
            expose_widget(p.widget);
            return;
        }
        if (!inside) {
            if (s->cancel_) s->finish(0);
            return;
        }
        if (item < 0) return;
        const Item& i = (*s->popups_[level].items)[item];
        if (!i.separator && !i.submenu && !(i.flags & ysfx_menu_item_disabled)) s->finish((int)i.id);
    }

    static void menu_key(void* w_, void* event, void*) {
        Lock l(mutex());
        auto* s = self(w_);
        if (s && XLookupKeysym((XKeyEvent*)event, 0) == XK_Escape) s->finish(0);
    }

    Xputty* app_;
    Widget_t* view_ = nullptr;
    std::deque<XEvent> incoming_;
    std::vector<uint8_t> front_;
    int front_w_ = 0, front_h_ = 0;
    std::map<unsigned int, Cursor> cursors_;
    unsigned int cursor_ = XC_left_ptr;

    std::condition_variable_any changed_;
    std::vector<Popup> popups_;
    const std::vector<Item>* request_ = nullptr;
    int request_x_ = 0, request_y_ = 0, result_ = 0;
    bool done_ = true, cancel_ = false;
    std::chrono::steady_clock::time_point beat_{};
};
