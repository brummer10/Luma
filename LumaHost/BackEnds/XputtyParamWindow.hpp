
/*
 * XputtyParamWindow.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include <X11/keysym.h>

#include "ParamModel.hpp"
#include "XputtyHostWindow.hpp"

/****************************************************************
    XputtyParamWindow.hpp - the editor for plugins without GUI:
        a list of the parameters with a search line.

        One widget draws the whole list, so the number of
        parameters doesn't matter.

        Threads: the events and the drawing run in the X thread,
        pump() in the thread of the host, where it asks the plugin
        for the values of the visible rows. m_ guards what both use.
****************************************************************/

class XputtyParamWindow : public XputtyHostWindow {
public:
    static constexpr int WIDTH = 560, HEAD = 36, ROW = 28, PANEL = 4 * ROW + 8;

    XputtyParamWindow(Xputty* app, ParamModel m)
        : XputtyHostWindow(app), model_(std::move(m)),
          values_(model_.params.size(), 0.0f), texts_(model_.params.size()) {
        build_rows();
    }

    ~XputtyParamWindow() override { destroy(); }

    // high enough for all rows, within limits
    int preferred_height() const override {
        return std::min<int>(600, HEAD + std::max<int>(4, (int)rows_shown_.size() + 1) * ROW);
    }

    bool create(int w, int h, const std::string& title) override {
        if (!XputtyHostWindow::create(w, h, title)) return false;
        list_ = create_widget(app_, container_, 0, 0, w, h);
        list_->parent_struct = this;
        list_->scale.gravity = NONE;
        list_->func.expose_callback = [](void* w_, void*) { self(w_)->draw((Widget_t*)w_); };
        list_->func.button_press_callback = [](void* w_, void* e, void*) {
            self(w_)->press((XButtonEvent*)e); };
        list_->func.button_release_callback = [](void* w_, void*, void*) { self(w_)->drag_ = -1; };
        list_->func.motion_callback = [](void* w_, void* e, void*) {
            self(w_)->motion((XMotionEvent*)e); };
        list_->func.double_click_callback = [](void* w_, void* e, void*) {
            self(w_)->double_click((XButtonEvent*)e); };
        list_->func.key_press_callback = [](void* w_, void* e, void*) {
            self(w_)->key((XKeyEvent*)e); };
        // libxputty keeps the mouse wheel for itself, take it before
        orig_event_ = list_->event_callback;
        list_->event_callback = &XputtyParamWindow::event_cb;
        set_resize_callback([this](int nw, int nh) {
            if (list_) XResizeWindow(app_->dpy, list_->widget, nw, nh);
        });
        return true;
    }

    void resize(int w, int h) override {
        XputtyHostWindow::resize(w, h);
        if (!list_) return;
        XLockDisplay(app_->dpy);
        XResizeWindow(app_->dpy, list_->widget, w, h);
        XFlush(app_->dpy);
        XUnlockDisplay(app_->dpy);
    }

    void destroy() override {
        list_ = nullptr;                    // destroyed with the window
        XputtyHostWindow::destroy();
    }

    // thread of the host, about 60 times a second
    void pump() override {
        if (!list_ || !visible() || ++tick_ % 3) return;
        std::vector<int> want;
        {
            std::lock_guard<std::mutex> l(m_);
            const int end = std::min<int>(scroll_ + page() + 1, (int)rows_shown_.size());
            for (int i = scroll_; i < end; ++i)
                if (rows_shown_[i].param >= 0) want.push_back(rows_shown_[i].param);
        }
        bool changed = pump_midi();
        for (int p : want) {
            const uint32_t port = model_.params[p].port;
            const float v = model_.get(port);
            std::string t = model_.text ? model_.text(port, v) : std::string();
            std::lock_guard<std::mutex> l(m_);
            if (v != values_[p] || t != texts_[p]) {
                values_[p] = v;
                texts_[p] = std::move(t);
                changed = true;
            }
        }
        if (changed && list_) {
            XLockDisplay(app_->dpy);
            expose_widget(list_);
            XFlush(app_->dpy);
            XUnlockDisplay(app_->dpy);
        }
    }

private:
    struct Row { int param; std::string group; };      // param -1: a group header

    static XputtyParamWindow* self(void* w) {
        return static_cast<XputtyParamWindow*>(((Widget_t*)w)->parent_struct);
    }

    static void event_cb(void* w, void* ev, Xputty* main, void* ud) {
        XEvent* e = static_cast<XEvent*>(ev);
        XputtyParamWindow* s = self(w);
        if (e->type == ButtonPress && (e->xbutton.button == Button4 || e->xbutton.button == Button5))
            s->press(&e->xbutton);
        else
            s->orig_event_(w, ev, main, ud);
    }

    static std::string lower(std::string s) {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    }

    // the parameters by group (in the order the groups appear), filtered by the search
    void build_rows() {
        std::vector<std::string> groups;
        for (const auto& p : model_.params)
            if (std::find(groups.begin(), groups.end(), p.group) == groups.end())
                groups.push_back(p.group);
        const std::string f = lower(search_);
        std::vector<Row> rows;
        for (const auto& g : groups) {
            bool header = g.empty();
            for (size_t i = 0; i < model_.params.size(); ++i) {
                const auto& p = model_.params[i];
                if (p.group != g) continue;
                if (!f.empty() && lower(p.name).find(f) == std::string::npos
                               && lower(g).find(f) == std::string::npos) continue;
                if (!header) { rows.push_back({-1, g}); header = true; }
                rows.push_back({(int)i, g});
            }
        }
        std::lock_guard<std::mutex> l(m_);
        rows_shown_ = std::move(rows);
        scroll_ = 0;
    }

    // thread of the host: anything new for the badges or the panel?
    bool pump_midi() {
        if (!model_.midi) return false;
        const uint32_t rev = model_.midi->revision();
        bool changed = rev != seen_;
        seen_ = rev;
        int sel;
        {
            std::lock_guard<std::mutex> l(m_);
            sel = sel_;
        }
        MidiMapping m;
        std::string lo, hi;
        if (sel >= 0 && model_.midi->get(model_.params[sel].port, m)) {
            const auto& c = model_.params[sel];
            if (model_.text) {
                lo = model_.text(c.port, c.to_value(m.lo));
                hi = model_.text(c.port, c.to_value(m.hi));
            }
            // a plugin which only shows the current value (VST2): percent
            if (lo.empty() || (m.lo != m.hi && lo == hi)) {
                lo = std::to_string((int)std::lround(m.lo * 100)) + " %";
                hi = std::to_string((int)std::lround(m.hi * 100)) + " %";
            }
        }
        std::lock_guard<std::mutex> l(m_);
        if (lo != lo_text_ || hi != hi_text_) {
            lo_text_ = lo;
            hi_text_ = hi;
            changed = true;
        }
        return changed;
    }

    // geometry
    int list_bottom() const { return height_ - (sel_ >= 0 ? PANEL : 0); }
    int page() const { return std::max<int>(1, (list_bottom() - HEAD) / ROW); }
    int max_scroll() const { return std::max<int>(0, (int)rows_shown_.size() - page()); }
    int name_w() const { return std::max<int>(120, width_ * 36 / 100); }
    int text_w() const { return std::max<int>(90, width_ * 22 / 100); }
    int ctl_x() const { return name_w() + 8; }
    int ctl_w() const { return std::max<int>(40, width_ - name_w() - text_w() - 30); }

    // the row under y, -1: none
    int row_at(int y) const {
        if (y < HEAD || y >= list_bottom()) return -1;
        const int r = scroll_ + (y - HEAD) / ROW;
        return r < (int)rows_shown_.size() ? r : -1;
    }

    static bool is_switch(const HostActions::CtrlInfo& c) { return c.stepped && c.steps == 1; }
    static bool is_choice(const HostActions::CtrlInfo& c) { return c.list && c.steps > 1; }

    float norm(int p) const {
        const auto& c = model_.params[p];
        return c.to_norm(values_[p]);
    }

    // norm() for the X thread, pump() may write the value meanwhile
    float current(int p) {
        std::lock_guard<std::mutex> l(m_);
        return norm(p);
    }

    void redraw() { if (list_) expose_widget(list_); }

    // X thread: a new value, n is 0..1
    void apply(int p, float n) {
        const auto& c = model_.params[p];
        const float v = c.to_value(n);
        {
            std::lock_guard<std::mutex> l(m_);
            values_[p] = v;
        }
        model_.set(c.port, v);
        redraw();
    }

    void step(int p, int dir) {
        const auto& c = model_.params[p];
        const float d = c.stepped && c.steps > 0 ? 1.0f / c.steps : 0.01f;
        apply(p, current(p) + dir * d);
    }

    void scroll_to(int s) {
        {
            std::lock_guard<std::mutex> l(m_);
            scroll_ = std::min<int>(max_scroll(), std::max<int>(0, s));
        }
        redraw();
    }

    void scroll_bar_to(int y) {
        const float n = (float)(y - HEAD) / std::max<int>(1, list_bottom() - HEAD);
        scroll_to((int)std::lround(n * rows_shown_.size()) - page() / 2);
    }

    void open_panel(int p) {
        close_panel();
        const int need = HEAD + PANEL + 3 * ROW;
        if (height_ < need) resize(width_, need);
        std::lock_guard<std::mutex> l(m_);
        height_ = std::max<int>(height_, need);
        sel_ = p;
        // keep the row in sight, the panel covers the lower ones
        for (int r = scroll_; r < (int)rows_shown_.size(); ++r)
            if (rows_shown_[r].param == p && r >= scroll_ + page()) scroll_ = r - page() + 1;
    }

    void close_panel() {
        commit_cc();
        if (model_.midi) model_.midi->cancel_learn();
        std::lock_guard<std::mutex> l(m_);
        sel_ = -1;
    }

    // the typed controller number
    void commit_cc() {
        if (!editing_) return;
        editing_ = false;
        if (sel_ < 0 || cc_edit_.empty()) return;
        const uint32_t port = model_.params[sel_].port;
        MidiMapping m;
        model_.midi->get(port, m);
        const int cc = std::atoi(cc_edit_.c_str());
        if (cc > 127) return;
        m.cc = cc;
        m.value = -1;
        model_.midi->cancel_learn();
        model_.midi->set(port, m);
    }

    // a click or the wheel (dir) in the panel
    void panel_press(XButtonEvent* e) {
        const uint32_t port = model_.params[sel_].port;
        const int line = (e->y - (height_ - PANEL) - 4) / ROW;
        const int dir = e->button == Button4 ? 1 : e->button == Button5 ? -1 : 0;
        if (e->button != Button1 && !dir) return;
        MidiMapping m;
        const bool mapped = model_.midi->get(port, m);
        const bool in_cc = line == 1 && e->x >= 118 && e->x < 164;
        if (!in_cc || dir) commit_cc();

        if (line == 0) {
            if (!dir && e->x >= width_ - 32) close_panel();
        } else if (line == 1) {
            if (!dir && e->x >= 12 && e->x < 90) {                 // learn
                if (model_.midi->learning(port)) model_.midi->cancel_learn();
                else model_.midi->learn(port);
            } else if (in_cc && !dir) {
                editing_ = true;
                cc_edit_.clear();
            } else if (in_cc && mapped) {
                m.cc = std::min<int>(127, std::max<int>(0, m.cc + dir));
                model_.midi->set(port, m);
            } else if (mapped && e->x >= 200 && e->x < 280) {      // channel: any, 1..16
                const int d = dir ? dir : (e->x < 227 ? -1 : 1);
                m.channel = (m.channel + 1 + d + 17) % 17 - 1;
                model_.midi->set(port, m);
            } else if (mapped && !dir && e->x >= width_ - 90) {
                model_.midi->remove(port);
            }
        } else if (mapped && (line == 2 || line == 3)) {
            float& v = line == 2 ? m.lo : m.hi;
            if (dir) v += dir * 0.01f;
            else if (e->x >= ctl_x() && e->x <= ctl_x() + ctl_w()) {
                drag_ = line == 2 ? RANGE_LO : RANGE_HI;
                v = (float)(e->x - ctl_x()) / ctl_w();
            } else return;
            v = std::min<float>(1.0f, std::max<float>(0.0f, v));
            model_.midi->set(port, m);
        }
        redraw();
    }

    void drag_range(int x) {
        MidiMapping m;
        if (sel_ < 0 || !model_.midi->get(model_.params[sel_].port, m)) return;
        float& v = drag_ == RANGE_LO ? m.lo : m.hi;
        v = std::min<float>(1.0f, std::max<float>(0.0f, (float)(x - ctl_x()) / ctl_w()));
        model_.midi->set(model_.params[sel_].port, m);
        redraw();
    }

    void press(XButtonEvent* e) {
        if (sel_ >= 0 && e->y >= height_ - PANEL) return panel_press(e);
        commit_cc();
        const int r = row_at(e->y);
        const int p = r < 0 ? -1 : rows_shown_[r].param;
        if (e->button == Button4 || e->button == Button5) {
            const int dir = e->button == Button4 ? 1 : -1;
            if ((e->state & ShiftMask) && p >= 0) step(p, dir);
            else scroll_to(scroll_ - 3 * dir);
            return;
        }
        if (e->button == Button3 && p >= 0 && model_.midi) {
            open_panel(p);
            return redraw();
        }
        if (e->button != Button1) return;
        if (e->x >= width_ - 12 && e->y >= HEAD) {
            drag_ = SCROLLBAR;
            scroll_bar_to(e->y);
            return;
        }
        if (p < 0 || e->x < ctl_x() || e->x > ctl_x() + ctl_w()) return;
        const auto& c = model_.params[p];
        if (is_switch(c)) apply(p, current(p) > 0.5f ? 0.0f : 1.0f);
        else if (is_choice(c)) step(p, e->x < ctl_x() + ctl_w() / 3 ? -1 : 1);
        else {
            drag_ = p;
            apply(p, (float)(e->x - ctl_x()) / ctl_w());
        }
    }

    void motion(XMotionEvent* e) {
        if (!(e->state & Button1Mask)) return;
        if (drag_ == SCROLLBAR) scroll_bar_to(e->y);
        else if (drag_ == RANGE_LO || drag_ == RANGE_HI) drag_range(e->x);
        else if (drag_ >= 0) apply(drag_, (float)(e->x - ctl_x()) / ctl_w());
    }

    // on the name: back to the default
    void double_click(XButtonEvent* e) {
        const int r = row_at(e->y);
        if (e->button != Button1 || r < 0 || rows_shown_[r].param < 0 || e->x >= name_w()) return;
        const auto& c = model_.params[rows_shown_[r].param];
        apply(rows_shown_[r].param, c.to_norm(c.def));
    }

    void key(XKeyEvent* k) {
        const KeySym sym = XLookupKeysym(k, 0);
        if (editing_) {                         // the field of the controller number
            char c[8] = {0};
            if (sym == XK_Return || sym == XK_KP_Enter) commit_cc();
            else if (sym == XK_Escape) editing_ = false;
            else if (sym == XK_BackSpace) { if (!cc_edit_.empty()) cc_edit_.pop_back(); }
            else if (os_get_keyboard_input(list_, k, c, sizeof(c) - 1) && c[0] >= '0' && c[0] <= '9'
                     && cc_edit_.size() < 3) cc_edit_ += c[0];
            return redraw();
        }
        if (sym == XK_Escape && search_.empty() && sel_ >= 0) {
            close_panel();
            return redraw();
        }
        if (sym == XK_Up)        return scroll_to(scroll_ - 1);
        if (sym == XK_Down)      return scroll_to(scroll_ + 1);
        if (sym == XK_Page_Up)   return scroll_to(scroll_ - page());
        if (sym == XK_Page_Down) return scroll_to(scroll_ + page());
        if (sym == XK_Escape) {
            search_.clear();
        } else if (sym == XK_BackSpace) {
            while (!search_.empty()) {                  // one UTF-8 character
                const unsigned char c = search_.back();
                search_.pop_back();
                if ((c & 0xC0) != 0x80) break;
            }
        } else {
            char buf[32] = {0};
            if (!os_get_keyboard_input(list_, k, buf, sizeof(buf) - 1)) return;
            if ((unsigned char)buf[0] < 32 || buf[0] == 127) return;
            search_ += buf;
        }
        build_rows();
        redraw();
    }

    // text, cut to the width
    static void label(cairo_t* cr, double x, double y, double w, std::string s) {
        cairo_text_extents_t ext;
        cairo_text_extents(cr, s.c_str(), &ext);
        if (ext.x_advance > w) {
            while (!s.empty() && ext.x_advance > w) {
                do s.pop_back(); while (!s.empty() && (s.back() & 0xC0) == 0x80);
                if (!s.empty() && (unsigned char)s.back() >= 0xC0) s.pop_back();
                cairo_text_extents(cr, (s + "...").c_str(), &ext);
            }
            s += "...";
        }
        cairo_move_to(cr, x, y);
        cairo_text_path(cr, s.c_str());
        cairo_fill(cr);
    }

    void draw(Widget_t* w) {
        Metrics_t m;
        os_get_window_metrics(w, &m);
        std::lock_guard<std::mutex> l(m_);
        width_ = m.width;
        height_ = m.height;
        scroll_ = std::min<int>(scroll_, max_scroll());
        cairo_t* cr = w->crb;
        cairo_set_source_rgb(cr, 0.125, 0.133, 0.149);
        cairo_paint(cr);
        widget_set_font_from_ttf(w, LDVAR_FONT(RobotoCondensedRegular_ttf),
                                    LDLEN_FONT(RobotoCondensedRegular_ttf));
        cairo_set_font_size(cr, 14.0);

        // the search line
        cairo_set_source_rgb(cr, 0.145, 0.153, 0.169);
        cairo_rectangle(cr, 0, 0, width_, HEAD);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, search_.empty() ? 0.55 : 0.95,
                                 search_.empty() ? 0.55 : 0.95,
                                 search_.empty() ? 0.58 : 0.95);
        label(cr, 12, 23, width_ - 24, search_.empty() ? (model_.midi ? "Type to search   -   right click: MIDI" : "Type to search")
                                             : search_ + "|");

        const int end = std::min<int>(scroll_ + page() + 1, (int)rows_shown_.size());
        cairo_save(cr);
        cairo_rectangle(cr, 0, HEAD, width_, list_bottom() - HEAD);
        cairo_clip(cr);
        for (int r = scroll_; r < end; ++r) {
            const int y = HEAD + (r - scroll_) * ROW;
            const Row& row = rows_shown_[r];
            if (row.param < 0) {
                cairo_set_source_rgb(cr, 0.45, 0.70, 0.95);
                label(cr, 12, y + 19, width_ - 30, row.group);
                continue;
            }
            const int p = row.param;
            const auto& c = model_.params[p];
            if (p == sel_) {
                cairo_set_source_rgb(cr, 0.17, 0.19, 0.23);
                cairo_rectangle(cr, 0, y, width_ - 10, ROW);
                cairo_fill(cr);
            }
            MidiMapping mm;
            const bool mapped = model_.midi && model_.midi->get(c.port, mm);
            cairo_set_source_rgb(cr, 0.85, 0.85, 0.87);
            label(cr, 12, y + 19, name_w() - (mapped ? 62 : 16), c.name);
            if (mapped) {
                cairo_set_source_rgb(cr, 0.95, 0.65, 0.25);
                label(cr, name_w() - 44, y + 19, 48, "CC " + std::to_string(mm.cc));
            }

            std::string t = texts_[p];
            if (t.empty()) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.3g", values_[p]);
                t = buf;
            }
            const int x = ctl_x(), cw = ctl_w();
            const float n = norm(p);
            if (is_choice(c)) {
                cairo_set_source_rgb(cr, 0.20, 0.21, 0.24);
                cairo_rectangle(cr, x, y + 4, cw, ROW - 8);
                cairo_fill(cr);
                cairo_set_source_rgb(cr, 0.95, 0.95, 0.95);
                label(cr, x + 6, y + 19, 10, "<");
                label(cr, x + cw - 14, y + 19, 10, ">");
                label(cr, x + 24, y + 19, cw - 48, t);
                continue;
            }
            if (is_switch(c)) {
                if (n > 0.5f) cairo_set_source_rgb(cr, 0.30, 0.55, 0.85);
                else          cairo_set_source_rgb(cr, 0.20, 0.21, 0.24);
                cairo_rectangle(cr, x, y + 6, 36, ROW - 12);
                cairo_fill(cr);
                cairo_set_source_rgb(cr, 0.95, 0.95, 0.95);
                cairo_rectangle(cr, x + (n > 0.5f ? 22 : 2), y + 8, 12, ROW - 16);
                cairo_fill(cr);
            } else {
                cairo_set_source_rgb(cr, 0.20, 0.21, 0.24);
                cairo_rectangle(cr, x, y + 11, cw, 6);
                cairo_fill(cr);
                cairo_set_source_rgb(cr, 0.30, 0.55, 0.85);
                cairo_rectangle(cr, x, y + 11, cw * n, 6);
                cairo_fill(cr);
                cairo_set_source_rgb(cr, 0.95, 0.95, 0.95);
                cairo_rectangle(cr, x + cw * n - 2, y + 7, 4, 14);
                cairo_fill(cr);
            }
            cairo_set_source_rgb(cr, 0.85, 0.85, 0.87);
            label(cr, x + cw + 10, y + 19, text_w() - 4, t);
        }

        cairo_restore(cr);
        if (sel_ >= 0) draw_panel(cr);

        // the scroll bar
        if (max_scroll() > 0) {
            const double h = list_bottom() - HEAD;
            const double len = std::max<double>(20.0, h * page() / rows_shown_.size());
            cairo_set_source_rgb(cr, 0.35, 0.36, 0.40);
            cairo_rectangle(cr, width_ - 8, HEAD + (h - len) * scroll_ / max_scroll(), 6, len);
            cairo_fill(cr);
        }
    }

    static void box(cairo_t* cr, double x, double y, double w, bool on = false) {
        if (on) cairo_set_source_rgb(cr, 0.30, 0.55, 0.85);
        else    cairo_set_source_rgb(cr, 0.22, 0.23, 0.26);
        cairo_rectangle(cr, x, y + 4, w, ROW - 8);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0.95, 0.95, 0.95);
    }

    // m_ is held
    void draw_panel(cairo_t* cr) {
        const auto& c = model_.params[sel_];
        const int top = height_ - PANEL;
        cairo_set_source_rgb(cr, 0.145, 0.153, 0.169);
        cairo_rectangle(cr, 0, top, width_, PANEL);
        cairo_fill(cr);
        MidiMapping m;
        const bool mapped = model_.midi->get(c.port, m);
        const bool learning = model_.midi->learning(c.port);
        int y = top + 4;
        cairo_set_source_rgb(cr, 0.45, 0.70, 0.95);
        label(cr, 12, y + 19, width_ - 60, "MIDI: " + c.name);
        label(cr, width_ - 22, y + 19, 12, "x");

        y += ROW;
        box(cr, 12, y, 78, learning);
        label(cr, 22, y + 19, 66, learning ? "waiting..." : "Learn");
        label(cr, 98, y + 19, 18, "CC");
        box(cr, 118, y, 46, editing_);
        label(cr, 126, y + 19, 36, editing_ ? cc_edit_ + "|" : mapped ? std::to_string(m.cc) : "-");
        label(cr, 176, y + 19, 22, "Ch");
        box(cr, 200, y, 80);
        label(cr, 206, y + 19, 10, "<");
        label(cr, 266, y + 19, 10, ">");
        label(cr, 226, y + 19, 36, !mapped || m.channel < 0 ? "any" : std::to_string(m.channel + 1));
        label(cr, 292, y + 19, 90, "value " + (mapped && m.value >= 0 ? std::to_string(m.value) : "-"));
        if (mapped) {
            box(cr, width_ - 90, y, 78);
            label(cr, width_ - 76, y + 19, 66, "Remove");
        }

        for (int i = 0; i < 2; ++i) {
            y += ROW;
            const float n = !mapped ? (float)i : i ? m.hi : m.lo;
            cairo_set_source_rgb(cr, 0.85, 0.85, 0.87);
            label(cr, 12, y + 19, 80, i ? "at CC 127" : "at CC 0");
            cairo_set_source_rgb(cr, 0.22, 0.23, 0.26);
            cairo_rectangle(cr, ctl_x(), y + 11, ctl_w(), 6);
            cairo_fill(cr);
            cairo_set_source_rgb(cr, 0.95, 0.65, 0.25);
            cairo_rectangle(cr, ctl_x() + ctl_w() * n - 2, y + 7, 4, 14);
            cairo_fill(cr);
            cairo_set_source_rgb(cr, 0.85, 0.85, 0.87);
            label(cr, ctl_x() + ctl_w() + 10, y + 19, text_w() - 4, mapped ? (i ? hi_text_ : lo_text_) : "");
        }
    }

    static constexpr int SCROLLBAR = -2, RANGE_LO = -3, RANGE_HI = -4;

    ParamModel model_;
    Widget_t* list_ = nullptr;
    decltype(Widget_t::event_callback) orig_event_ = nullptr;
    std::mutex m_;                          // values_, texts_, rows_shown_, scroll_, size
    std::vector<float> values_;
    std::vector<std::string> texts_;
    std::vector<Row> rows_shown_;
    std::string search_;
    int scroll_ = 0, width_ = WIDTH, height_ = 600;
    int drag_ = -1;
    int sel_ = -1;                          // the parameter of the panel, -1: closed (m_)
    std::string lo_text_, hi_text_;         // the range as the plugin shows it (m_)
    std::string cc_edit_;
    bool editing_ = false;
    uint32_t seen_ = 0;
    unsigned tick_ = 0;
};
