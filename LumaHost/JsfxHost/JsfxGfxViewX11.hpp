
/*
 * JsfxGfxViewX11.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <cstring>
#include <thread>

#include <cairo/cairo-xlib.h>

#include "JsfxGfxView.hpp"

/****************************************************************
    JsfxGfxViewX11 - a plain X11 child window with its own
    connection. The popup menu is drawn with cairo and runs its
    own event loop.
****************************************************************/

class JsfxGfxViewX11 : public JsfxGfxView {
public:
    ~JsfxGfxViewX11() override { close(); }

protected:
    bool create_view(unsigned long parent, int w, int h) override {
        dpy_ = XOpenDisplay(nullptr);
        if (!dpy_) return false;
        XWindowAttributes pa;
        if (!XGetWindowAttributes(dpy_, parent, &pa)) { destroy_view(); return false; }
        depth_ = pa.depth;
        visual_ = pa.visual;
        XSetWindowAttributes a{};
        a.background_pixmap = None;            // no flicker on resize
        a.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                       EnterWindowMask | LeaveWindowMask | KeyPressMask | KeyReleaseMask | FocusChangeMask;
        win_ = XCreateWindow(dpy_, parent, 0, 0, w, h, 0, depth_, InputOutput, visual_,
                             CWBackPixmap | CWEventMask, &a);
        XMapWindow(dpy_, win_);
        gc_ = XCreateGC(dpy_, win_, 0, nullptr);
        XFlush(dpy_);
        return true;
    }

    void destroy_view() override {
        if (!dpy_) return;
        if (gc_) XFreeGC(dpy_, gc_);
        if (win_) XDestroyWindow(dpy_, win_);
        for (auto& c : cursors_) XFreeCursor(dpy_, c.second);
        XCloseDisplay(dpy_);
        dpy_ = nullptr;
        gc_ = nullptr;
        win_ = 0;
        cursors_.clear();
        cursor_ = XC_left_ptr;
    }

    void resize_view(int w, int h) override { XResizeWindow(dpy_, win_, w, h); }

    void collect(std::deque<XEvent>& q) override {
        while (XPending(dpy_)) {
            XEvent ev;
            XNextEvent(dpy_, &ev);
            if (ev.xany.window != win_) continue;
            if (ev.type == Expose) expose_ = true;
            else q.push_back(ev);
        }
    }

    void present() override { expose_ = true; }

    void flush() override {
        if (expose_) { blit(); expose_ = false; }
        XFlush(dpy_);
    }

    void set_shape(unsigned int shape) override {
        if (shape == cursor_) return;
        cursor_ = shape;
        auto it = cursors_.find(shape);
        if (it == cursors_.end()) it = cursors_.emplace(shape, XCreateFontCursor(dpy_, shape)).first;
        XDefineCursor(dpy_, win_, it->second);
    }

    void focus_view(Time time) override { XSetInputFocus(dpy_, win_, RevertToParent, time); }

    void blit() {
        if (depth_ == 32)                        // the window has alpha, gfx does not care
            for (size_t i = 3; i < pixels_.size(); i += 4) pixels_[i] = 0xff;
        XImage* img = XCreateImage(dpy_, visual_, depth_, ZPixmap, 0,
                                   reinterpret_cast<char*>(pixels_.data()), w_, h_, 32, w_ * 4);
        if (!img) return;
        XPutImage(dpy_, win_, gc_, img, 0, 0, 0, 0, w_, h_);
        img->data = nullptr;                     // the buffer stays ours
        XDestroyImage(img);
    }

private:
    static constexpr int ROW = 24, PAD = 4, MARK = 22, ARROW = 24;

    struct Popup {
        Window win = 0;
        int x = 0, y = 0, w = 0, h = 0, hover = -1, scroll = 0;
        const std::vector<Item>* items = nullptr;
    };

    static int item_height(const Item& i) { return i.separator ? 9 : ROW; }

    static void set_font(cairo_t* cr) {
        cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 13);
    }

    Popup make_popup(const std::vector<Item>& items, int x, int y) {
        Popup p;
        p.items = &items;
        cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1, 1);
        cairo_t* cr = cairo_create(s);
        set_font(cr);
        double text = 80;
        int h = 2 * PAD;
        for (const Item& i : items) {
            cairo_text_extents_t e;
            cairo_text_extents(cr, i.name.c_str(), &e);
            text = std::max<double>(text, e.x_advance);
            h += item_height(i);
        }
        cairo_destroy(cr);
        cairo_surface_destroy(s);
        const int screen = DefaultScreen(dpy_);
        const int sw = DisplayWidth(dpy_, screen), sh = DisplayHeight(dpy_, screen);
        p.w = std::min<int>(sw, (int)text + MARK + ARROW);
        p.h = std::min<int>(sh, h);
        p.x = std::max<int>(0, std::min<int>(x, sw - p.w));
        p.y = std::max<int>(0, std::min<int>(y, sh - p.h));
        XSetWindowAttributes a{};
        a.override_redirect = True;
        a.event_mask = ExposureMask;
        p.win = XCreateWindow(dpy_, RootWindow(dpy_, screen), p.x, p.y, p.w, p.h, 0, CopyFromParent,
                              InputOutput, CopyFromParent, CWOverrideRedirect | CWEventMask, &a);
        XMapRaised(dpy_, p.win);
        return p;
    }

    void draw(const Popup& p) {
        cairo_surface_t* s = cairo_xlib_surface_create(dpy_, p.win,
                DefaultVisual(dpy_, DefaultScreen(dpy_)), p.w, p.h);
        cairo_t* cr = cairo_create(s);
        cairo_push_group(cr);
        cairo_set_source_rgb(cr, 0.145, 0.153, 0.169);
        cairo_paint(cr);
        set_font(cr);
        int y = PAD - p.scroll;
        for (size_t n = 0; n < p.items->size(); ++n) {
            const Item& i = (*p.items)[n];
            const int h = item_height(i);
            if (i.separator) {
                cairo_set_source_rgb(cr, 0.30, 0.31, 0.34);
                cairo_rectangle(cr, 6, y + h / 2, p.w - 12, 1);
                cairo_fill(cr);
            } else {
                const bool off = i.flags & ysfx_menu_item_disabled;
                if ((int)n == p.hover && !off) {
                    cairo_set_source_rgb(cr, 0.180, 0.300, 0.480);
                    cairo_rectangle(cr, 2, y, p.w - 4, h);
                    cairo_fill(cr);
                }
                const double c = off ? 0.45 : 0.90;
                cairo_set_source_rgb(cr, c, c, c);
                if (i.flags & ysfx_menu_item_checked) {
                    cairo_arc(cr, MARK / 2.0, y + h / 2.0, 3.5, 0, 6.2832);
                    cairo_fill(cr);
                }
                cairo_move_to(cr, MARK, y + 16);
                cairo_show_text(cr, i.name.c_str());
                if (i.submenu) {
                    cairo_move_to(cr, p.w - 14, y + 7);
                    cairo_line_to(cr, p.w - 8, y + h / 2.0);
                    cairo_line_to(cr, p.w - 14, y + h - 7);
                    cairo_fill(cr);
                }
            }
            y += h;
        }
        cairo_set_source_rgb(cr, 0.30, 0.31, 0.34);
        cairo_set_line_width(cr, 1);
        cairo_rectangle(cr, 0.5, 0.5, p.w - 1, p.h - 1);
        cairo_stroke(cr);
        cairo_pop_group_to_source(cr);
        cairo_paint(cr);
        cairo_destroy(cr);
        cairo_surface_destroy(s);
    }

    // the popup and item under a position on the screen
    static bool hit(const std::vector<Popup>& stack, int x, int y, int& level, int& item) {
        for (int l = (int)stack.size() - 1; l >= 0; --l) {
            const Popup& p = stack[l];
            if (x < p.x || y < p.y || x >= p.x + p.w || y >= p.y + p.h) continue;
            level = l;
            item = -1;
            int top = p.y + PAD - p.scroll;
            for (size_t n = 0; n < p.items->size(); ++n) {
                const int h = item_height((*p.items)[n]);
                if (y >= top && y < top + h) { item = (int)n; break; }
                top += h;
            }
            return true;
        }
        return false;
    }

    int run_menu(const std::vector<Item>& items, int x, int y) override {
        int rx = 0, ry = 0;
        Window child;
        XTranslateCoordinates(dpy_, win_, DefaultRootWindow(dpy_), x, y, &rx, &ry, &child);
        // beside the pointer: the release of the opening click selects nothing
        std::vector<Popup> stack{make_popup(items, rx + 2, ry + 2)};
        XSync(dpy_, False);
        const Window grab = stack[0].win;
        bool grabbed = false;
        for (int i = 0; i < 50 && !grabbed; ++i) {       // the window has to be viewable
            grabbed = XGrabPointer(dpy_, grab, False,
                    ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                    GrabModeAsync, GrabModeAsync, None, None, CurrentTime) == GrabSuccess;
            if (!grabbed) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (grabbed) XGrabKeyboard(dpy_, grab, False, GrabModeAsync, GrabModeAsync, CurrentTime);

        int result = 0;
        bool done = !grabbed;
        while (!done && !(abort_ && abort_())) {
            if (!XPending(dpy_)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            XEvent ev;
            XNextEvent(dpy_, &ev);
            int level = 0, item = -1;
            if (ev.type == Expose) {
                if (ev.xexpose.window == win_) blit();
                for (const Popup& p : stack)
                    if (p.win == ev.xexpose.window) draw(p);
            } else if (ev.type == MotionNotify) {
                if (!hit(stack, ev.xmotion.x_root, ev.xmotion.y_root, level, item)) continue;
                if (stack[level].hover == item) continue;
                stack[level].hover = item;
                while ((int)stack.size() > level + 1) {
                    XDestroyWindow(dpy_, stack.back().win);
                    stack.pop_back();
                }
                draw(stack[level]);
                if (item < 0) continue;
                const Item& i = (*stack[level].items)[item];
                if (!i.submenu || (i.flags & ysfx_menu_item_disabled)) continue;
                int top = stack[level].y + PAD - stack[level].scroll;
                for (int n = 0; n < item; ++n) top += item_height((*stack[level].items)[n]);
                stack.push_back(make_popup(i.sub, stack[level].x + stack[level].w - 2, top - PAD));
            } else if (ev.type == ButtonPress || ev.type == ButtonRelease) {
                const bool inside = hit(stack, ev.xbutton.x_root, ev.xbutton.y_root, level, item);
                if (ev.xbutton.button == Button4 || ev.xbutton.button == Button5) {
                    if (!inside || ev.type != ButtonPress) continue;
                    Popup& p = stack[level];
                    int full = 2 * PAD;
                    for (const Item& i : *p.items) full += item_height(i);
                    p.scroll += ev.xbutton.button == Button4 ? -ROW : ROW;
                    p.scroll = std::max<int>(0, std::min<int>(p.scroll, full - p.h));
                    hit(stack, ev.xbutton.x_root, ev.xbutton.y_root, level, p.hover);
                    draw(p);
                } else if (!inside) {
                    done = ev.type == ButtonPress;      // a click outside cancels
                } else if (ev.type == ButtonRelease && item >= 0) {
                    const Item& i = (*stack[level].items)[item];
                    if (!i.separator && !i.submenu && !(i.flags & ysfx_menu_item_disabled)) {
                        result = (int)i.id;
                        done = true;
                    }
                }
            } else if (ev.type == KeyPress) {
                done = XLookupKeysym(&ev.xkey, 0) == XK_Escape;
            }
        }
        XUngrabKeyboard(dpy_, CurrentTime);
        XUngrabPointer(dpy_, CurrentTime);
        for (const Popup& p : stack) XDestroyWindow(dpy_, p.win);
        XFlush(dpy_);
        return result;
    }

    Window win_ = 0;
    GC gc_ = nullptr;
    Visual* visual_ = nullptr;
    int depth_ = 24;
    bool expose_ = false;
    std::map<unsigned int, Cursor> cursors_;
    unsigned int cursor_ = XC_left_ptr;
};
