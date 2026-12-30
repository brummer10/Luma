
/*
 * JsfxGfxView.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>

#include <ysfx.h>

/****************************************************************
    JsfxGfxView - show the @gfx section of a JSFX effect.

    The part which does not depend on the toolkit: the buffer @gfx
    draws into, mouse and keyboard, the frame rate, cursors and the
    description of a menu. A view puts a window into the IHostWindow,
    collects its events, shows the buffer and runs the menus:
    JsfxGfxViewX11 (plain Xlib), JsfxGfxViewXputty (libxputty).

    All public calls belong to one thread. gfx_showmenu() has to
    return the choice, so that thread is blocked until the menu is
    closed (audio goes on).
****************************************************************/

class JsfxGfxView {
public:
    JsfxGfxView() = default;
    virtual ~JsfxGfxView() = default;
    JsfxGfxView(const JsfxGfxView&) = delete;
    JsfxGfxView& operator=(const JsfxGfxView&) = delete;

    // abort: true ends an open menu (the host is going away)
    bool open(ysfx_t* fx, unsigned long parent, int w, int h, std::function<bool()> abort) {
        if (fx_ || !fx || !parent) return false;
        abort_ = std::move(abort);
        w_ = clamp_size(w);
        h_ = clamp_size(h);
        if (!create_view(parent, w_, h_)) return false;
        fx_ = fx;
        setup_buffer();
        return true;
    }

    // every view calls it from its destructor
    void close() {
        if (!fx_) return;
        destroy_view();
        fx_ = nullptr;
        events_.clear();
    }

    void resize(int w, int h) {
        if (!fx_) return;
        w = clamp_size(w);
        h = clamp_size(h);
        if (w == w_ && h == h_) return;
        w_ = w;
        h_ = h;
        resize_view(w_, h_);
        setup_buffer();
        next_frame_ = {};
    }

    // handle the events and draw, called often. visible: the window is shown
    void pump(bool visible) {
        if (!fx_) return;
        collect(events_);
        bool click_done = false;
        while (!events_.empty() && !click_done) {
            XEvent ev = events_.front();
            // a release which no frame has seen pressed waits for the next call
            click_done = !handle(ev);
            if (!click_done) events_.pop_front();
        }
        const auto now = std::chrono::steady_clock::now();
        if (visible && (click_done || now >= next_frame_)) {
            const uint32_t fps = std::max<uint32_t>(1, std::min<uint32_t>(60, ysfx_get_requested_framerate(fx_)));
            next_frame_ = now + std::chrono::milliseconds(1000 / fps);
            frame();
        }
        flush();
    }

protected:
    struct Item {
        std::string name;
        uint32_t id = 0, flags = 0;
        bool separator = false, submenu = false;
        std::vector<Item> sub;
    };
    virtual bool create_view(unsigned long parent, int w, int h) = 0;
    virtual void destroy_view() = 0;
    virtual void resize_view(int w, int h) = 0;
    // add the new events of the window to q
    virtual void collect(std::deque<XEvent>& q) = 0;
    // pixels_ holds a new frame
    virtual void present() = 0;
    virtual void flush() = 0;
    virtual void set_shape(unsigned int shape) = 0;
    virtual void focus_view(Time time) = 0;
    // x, y: in the view. Returns the id of the entry, 0 for none
    virtual int run_menu(const std::vector<Item>& items, int x, int y) = 0;

    Display* dpy_ = nullptr;
    int w_ = 0, h_ = 0;
    std::vector<uint8_t> pixels_;            // BGRA, what @gfx draws into
    std::function<bool()> abort_;
    bool over_ = false, focus_ = false;

private:
    static int clamp_size(int v) { return std::max<int>(16, std::min<int>(4096, v)); }

    void setup_buffer() {
        pixels_.assign((size_t)w_ * h_ * 4, 0);
        ysfx_gfx_config_t gc{};
        gc.user_data = this;
        gc.pixel_width = w_;
        gc.pixel_height = h_;
        gc.pixels = pixels_.data();
        gc.scale_factor = 1.0;
        gc.show_menu = &JsfxGfxView::show_menu;
        gc.set_cursor = &JsfxGfxView::set_cursor;
        gc.get_drop_file = [](void*, int32_t) -> const char* { return nullptr; };
        ysfx_gfx_setup(fx_, &gc);
    }

    void frame() {
        ysfx_gfx_set_window_state(fx_, focus_, true, over_);
        for (const Key& k : keys_) ysfx_gfx_add_key(fx_, k.mods, k.key, k.press);
        keys_.clear();
        ysfx_gfx_update_mouse(fx_, mods_, mx_, my_, buttons_, wheel_, hwheel_);
        wheel_ = hwheel_ = 0;
        unseen_ = 0;
        if (ysfx_gfx_run(fx_)) present();
    }

    static uint32_t modifiers(unsigned int state) {
        uint32_t m = 0;
        if (state & ShiftMask) m |= ysfx_mod_shift;
        if (state & ControlMask) m |= ysfx_mod_ctrl;
        if (state & Mod1Mask) m |= ysfx_mod_alt;
        if (state & Mod4Mask) m |= ysfx_mod_super;
        return m;
    }

    static uint32_t key_of(XKeyEvent& e) {
        char text[8] = {0};
        KeySym sym = 0;
        XKeyEvent plain = e;
        plain.state &= ~(ControlMask | Mod1Mask);      // the letter, not the control code
        const int n = XLookupString(&plain, text, sizeof(text), &sym, nullptr);
        if (sym >= XK_F1 && sym <= XK_F12) return ysfx_key_f1 + (uint32_t)(sym - XK_F1);
        switch (sym) {
            case XK_Left: case XK_KP_Left: return ysfx_key_left;
            case XK_Right: case XK_KP_Right: return ysfx_key_right;
            case XK_Up: case XK_KP_Up: return ysfx_key_up;
            case XK_Down: case XK_KP_Down: return ysfx_key_down;
            case XK_Page_Up: return ysfx_key_page_up;
            case XK_Page_Down: return ysfx_key_page_down;
            case XK_Home: return ysfx_key_home;
            case XK_End: return ysfx_key_end;
            case XK_Insert: return ysfx_key_insert;
            case XK_Delete: return ysfx_key_delete;
            case XK_BackSpace: return ysfx_key_backspace;
            case XK_Escape: return ysfx_key_escape;
            case XK_Return: case XK_KP_Enter: return 13;
            case XK_Tab: return 9;
            default: return n == 1 ? (uint32_t)(unsigned char)text[0] : 0;
        }
    }

    // false: a button was released which no frame has seen pressed yet
    bool handle(XEvent& ev) {
        switch (ev.type) {
            case EnterNotify: over_ = true; break;
            case LeaveNotify: over_ = false; break;
            case FocusIn: focus_ = true; break;
            case FocusOut: focus_ = false; break;
            case MotionNotify:
                mx_ = ev.xmotion.x; my_ = ev.xmotion.y; mods_ = modifiers(ev.xmotion.state);
                break;
            case ButtonPress:
            case ButtonRelease: {
                XButtonEvent& b = ev.xbutton;
                const bool press = ev.type == ButtonPress;
                const uint32_t bit = b.button == Button1 ? ysfx_button_left
                                   : b.button == Button2 ? ysfx_button_middle
                                   : b.button == Button3 ? ysfx_button_right : 0;
                if (!press && (unseen_ & bit)) return false;
                mx_ = b.x; my_ = b.y; mods_ = modifiers(b.state);
                if (b.button >= 4 && b.button <= 7) {
                    // one notch is 120 in mouse_wheel, ysfx multiplies with 512
                    const double d = 120.0 / 512.0;
                    if (press && b.button <= 5) wheel_ += b.button == 4 ? d : -d;
                    if (press && b.button >= 6) hwheel_ += b.button == 7 ? d : -d;
                    break;
                }
                if (press) {
                    buttons_ |= bit;
                    unseen_ |= bit;
                    focus_view(b.time);
                } else {
                    buttons_ &= ~bit;
                }
                break;
            }
            case KeyPress:
            case KeyRelease: {
                const bool press = ev.type == KeyPress;
                const unsigned int code = ev.xkey.keycode;
                uint32_t key = key_of(ev.xkey);
                // release what was pressed, even when shift changed meanwhile
                if (press) down_[code] = key;
                else if (down_.count(code)) { key = down_[code]; down_.erase(code); }
                if (key) keys_.push_back({modifiers(ev.xkey.state), key, press});
                break;
            }
            default: break;
        }
        return true;
    }

    static void set_cursor(void* self, int32_t id) {
        unsigned int shape = XC_left_ptr;      // the ids are those of Windows
        switch (id) {
            case 32513: shape = XC_xterm; break;
            case 32514: shape = XC_watch; break;
            case 32515: shape = XC_crosshair; break;
            case 32642: shape = XC_bottom_right_corner; break;
            case 32643: shape = XC_bottom_left_corner; break;
            case 32644: shape = XC_sb_h_double_arrow; break;
            case 32645: shape = XC_sb_v_double_arrow; break;
            case 32646: shape = XC_fleur; break;
            case 32649: shape = XC_hand2; break;
            default: break;
        }
        static_cast<JsfxGfxView*>(self)->set_shape(shape);
    }

    static std::vector<Item> build(const ysfx_menu_t& m) {
        std::vector<std::vector<Item>> stack(1);
        for (uint32_t i = 0; i < m.insn_count; ++i) {
            const ysfx_menu_insn_t& in = m.insns[i];
            Item it;
            it.name = in.name ? in.name : "";
            it.flags = in.item_flags;
            if (in.opcode == ysfx_menu_item) { it.id = in.id; stack.back().push_back(it); }
            else if (in.opcode == ysfx_menu_separator) { it.separator = true; stack.back().push_back(it); }
            else if (in.opcode == ysfx_menu_sub) stack.emplace_back();
            else if (in.opcode == ysfx_menu_endsub && stack.size() > 1) {
                it.submenu = true;
                it.sub = std::move(stack.back());
                stack.pop_back();
                stack.back().push_back(std::move(it));
            }
        }
        return stack.front();
    }

    static int32_t show_menu(void* self_, const char* spec, int32_t x, int32_t y) {
        auto* self = static_cast<JsfxGfxView*>(self_);
        ysfx_menu_u menu(ysfx_parse_menu(spec));
        if (!menu) return 0;
        const std::vector<Item> items = build(*menu);
        if (items.empty()) return 0;
        const int r = self->run_menu(items, x, y);
        // the menu took the release of the button
        self->buttons_ = self->unseen_ = 0;
        return r;
    }

    struct Key { uint32_t mods, key; bool press; };

    ysfx_t* fx_ = nullptr;
    std::deque<XEvent> events_;
    std::map<unsigned int, uint32_t> down_;
    std::vector<Key> keys_;
    int mx_ = 0, my_ = 0;
    uint32_t mods_ = 0, buttons_ = 0, unseen_ = 0;
    double wheel_ = 0, hwheel_ = 0;
    std::chrono::steady_clock::time_point next_frame_{};
};
