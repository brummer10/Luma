
/*
 * PatchbayWindow.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

// std headers first: xputty.h defines min()/max() macros
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#ifndef ISPLUG
#include "JackPatchbay.h"
#endif
#include "PatchbayModel.h"
#include "HostActions.hpp"
#include "X11Geometry.hpp"

#include "xwidgets.h"
#include <X11/keysym.h>
#include <cairo/cairo.h>

/****************************************************************
    PatchbayWindow.h - patchbay canvas for the Luma JACK clients

    - every JACK client is a node, inputs left, outputs right
    - drag from a port to a compatible port to connect
    - right click on a cable to disconnect
    - drag a node to move it, drag the background to pan, wheel zooms
    - double click on the header of a Luma node: show/hide the plugin GUI
    - right click on the header of a Luma node: menu (show/hide GUI, close plugin)
    - A: show all JACK clients / only Luma + system
    - R: reset layout, P: show/hide the plugin dock, Esc: hide window
    - the dock at the bottom holds what the owner of the window puts into it
      (build_dock), Luma: plugin list with search, session buttons
****************************************************************/

class PatchbayWindow {
public:
    Widget_t* win = nullptr;
    // the registry of the plugins this patchbay controls
    HostActions* actions = &HostActions::global();

    // What the window shows. Without a model the JACK graph is used. Has to
    // be called before the first show().
    void set_model(std::unique_ptr<IPatchbayModel> m) { if (!win) pb = std::move(m); }

    // The model if none was set. The standalone without the internal engine uses
    // JACK. The plugin has no JACK: its model is set by attach() or there is none.
    bool ensure_default_model() {
        #ifndef ISPLUG
        if (!pb) pb = std::make_unique<JackPatchbay>();
        #endif
        return pb != nullptr;
    }

    // The model (the graph), created and opened when needed. For code that
    // needs the graph without the window.
    IPatchbayModel* ensure_model() {
        if (!ensure_default_model()) return nullptr;
        if (!pb->is_open()) pb->open();
        return pb.get();
    }

    void hide() { if (win) widget_hide(win); }

    // Session: the view of the window. The positions are of the nodes the
    // user has placed, the others follow the signal flow.
    PbView view_state() const {
        PbView v;
        v.open = shown;
        v.show_all = show_all;
        v.auto_fit = auto_fit;
        v.dock = dock_on;
        v.zoom = zoom;
        v.x = ox;
        v.y = oy;
        for (auto& id : user_pos_) {
            auto it = pos_.find(id);
            if (it != pos_.end()) v.nodes[id] = it->second;
        }
        return v;
    }

    void set_view_state(const PbView& v) {
        show_all = v.show_all;
        auto_fit = v.auto_fit;
        set_dock(v.dock);
        zoom = v.zoom;
        ox = v.x;
        oy = v.y;
        for (auto& n : nodes) n.pos = nullptr; // they point into pos_
        pos_.clear();
        user_pos_.clear();
        for (auto& n : v.nodes) {
            pos_[n.first] = n.second;
            user_pos_.insert(n.first);
        }
        layout_dirty = true;
        dirty.store(true);
        redraw();
    }

    // Actions of the menu on the background of the window: 0 open session,
    // 1 save session, 2 save session as. The widget is the parent for dialogs.
    std::function<void(int, Widget_t*)> on_session_action;
    // another channel layout for a plugin ("4/2"), picked in the menu of its node
    std::function<void(const std::string&, const std::string&)> on_layout;

    // The patchbay is the main window of the application: closing it ends the
    // application and Esc does not hide it. Has to be called before show().
    void set_main_window(bool m) { main_win_ = m; if (win && m) win->flags &= ~HIDE_ON_DELETE; }

    Widget_t* widget() const { return win; }

    // The top level window the patchbay is in (standalone: its own, plugin: the
    // window of the host). The GUIs of the plugins stay above it. 0 as long as
    // it is not on the screen: nothing can be above a window that isn't there.
    unsigned long toplevel_xid() const {
        if (!win) return 0;
        Display* d = win->app->dpy;
        Window top = 0;
        XLockDisplay(d);
        XWindowAttributes a;
        if (XGetWindowAttributes(d, win->widget, &a) && a.map_state == IsViewable)
            top = x11geo::client_toplevel(d, win->widget);
        XUnlockDisplay(d);
        return (unsigned long)top;
    }

    // The window is a child of a window of the host (the plugin). Like the main
    // window: nobody closes it, Esc doesn't hide it. Before show().
    void set_embedded(unsigned long parent) { embed_parent_ = parent; main_win_ = true; }

    // Move the window to another parent, 0: the root window (the host takes its
    // window away).
    void reparent(unsigned long parent) {
        if (!win) return;
        Display* d = win->app->dpy;
        Window p = parent ? (Window)parent : DefaultRootWindow(d);
        XLockDisplay(d);
        XReparentWindow(d, win->widget, p, 0, 0);
        // The server has to be done before we return: the host destroys its window
        // next, from its own connection, and takes our window with it.
        XSync(d, False);
        XUnlockDisplay(d);
    }

    void window_size(int& w, int& h) const {
        w = win ? win->width : START_W;
        h = win ? win->height : START_H;
    }

    bool resize_window(int w, int h) {
        if (!win || w < 100 || h < 100) return false;
        Display* d = win->app->dpy;
        XLockDisplay(d);
        XResizeWindow(d, win->widget, (unsigned)w, (unsigned)h);
        XFlush(d);
        XUnlockDisplay(d);
        return true;
    }
    bool is_main_window() const { return main_win_; }
    void set_title(const char* t) { if (win) widget_set_title(win, t); }

    // The dock at the bottom of the window. The owner fills it: build_dock gets
    // the window as parent and the y position of the top of the dock (for the
    // initial size of the window), everything it creates there belongs to the
    // dock. It is called once, when the window is created.
    static constexpr int DOCK_H = 190, START_W = 920, START_H = 560;
    std::function<void(Widget_t* parent, int dock_y)> build_dock;

    bool dock_visible() const { return dock_on && !dock_widgets.empty(); }

    void set_dock(bool on) {
        dock_on = on;
        apply_dock();
        layout_dirty = true;
        dirty.store(true);
        redraw();
    }

    void toggle_dock() { set_dock(!dock_on); }

    void fit_view() { reset_view(); redraw(); }

    // open (or raise) the patchbay window
    void show(Xputty* app) {
        if (!ensure_default_model()) return;
        if (!win) create(app);
        dirty.store(true);
        if (!pb->is_open()) pb->open();
        widget_show_all(win);
        apply_dock();
        shown = true;
        expose_widget(win);
    }

    // create the window, don't show it (the plugin: the host asks for the GUI
    // and puts it into its window before it is shown)
    void prepare(Xputty* app) {
        if (!ensure_default_model()) return;
        if (!win) create(app);
        dirty.store(true);
        if (!pb->is_open()) pb->open();
    }

    // call before the X connection is closed
    void shutdown() {
        if (pb) pb->close(); // no callbacks after this
        {
            std::lock_guard<std::mutex> l(nmtx);
            nstop = true;
        }
        ncv.notify_all();
        if (notifier.joinable()) notifier.join();
    }

    ~PatchbayWindow() { shutdown(); }

private:
    enum class Kind { Client, Capture, Playback };
    enum class Drag { Idle, Pan, Node, Link };

    struct Node {
        std::string id;
        std::string title;
        Kind kind = Kind::Client;
        bool luma = false;
        uint32_t latency = 0; // samples, the plugin reports it
        std::vector<const PbPort*> in, out;
        double w = 0, h = 0;
        int layer = 1;
        std::pair<double,double>* pos = nullptr;
    };

    struct PortHit {
        const PbPort* port = nullptr;
        bool is_output = false;
        double x = 0, y = 0;
    };

    static constexpr double HEADER = 22, ROW = 18, PAD = 10, TOPBAR = 28, TB_DOCK_X = 250, LATROW = 14;

    std::unique_ptr<IPatchbayModel> pb;
    std::atomic<bool> dirty{true};
    bool layout_dirty = true;
    bool show_all = false;
    bool main_win_ = false;
    unsigned long embed_parent_ = 0;
    bool dock_on = true;
    bool show_pop = true;
    std::vector<Widget_t*> dock_widgets; // what build_dock created

    PbSnapshot snap;
    std::vector<Node> nodes;
    std::map<std::string, int> node_of_port;
    std::map<std::string, std::pair<double,double>> pos_;
    std::set<std::string> user_pos_; // nodes the user placed by hand

    double ox = 0, oy = 0; // view offset (pan), screen pixels
    double zoom = 1.0; // view scale
    bool auto_fit = true; // fit graph into the window until the user takes over
    double press_x = 0, press_y = 0; // where the last button press happened
    bool node_moved = false; // the node drag moved more than a click
    static inline vfunc orig_event = nullptr;
    // JACK callbacks only wake this thread, it requests the redraw. The JACK
    // server waits for the callbacks, they must never block on the X display lock.
    std::thread notifier;
    std::mutex nmtx;
    std::condition_variable ncv;
    bool npending = false;
    bool nstop = false;
    bool shown = false; // the window is mapped
    Widget_t* bg_menu = nullptr; // context menu of the background
    Widget_t* menu = nullptr; // context menu of a Luma node
    std::string menu_node; // node the menu was opened for
    std::vector<std::string> menu_layouts;              // the entries after the first two
    std::map<std::string, Widget_t*> layout_menus;
    std::map<std::string, std::string> menu_texts;      // their labels, never move
    double mx = 0, my = 0; // mouse, screen coordinates
    double wmx = 0, wmy = 0; // mouse, world (graph) coordinates
    Drag drag = Drag::Idle;
    double drag_x = 0, drag_y = 0; // grab offset / pan start
    int drag_node = -1;
    PortHit link_from;
    int hover_link = -1;


    /************************************************************
        window setup
    ************************************************************/
    void create(Xputty* app) {
        win = create_window(app, embed_parent_ ? (Window)embed_parent_ : DefaultRootWindow(app->dpy),
                            160, 120, START_W, START_H);
        win->parent_struct = this;
        if (!main_win_) win->flags |= HIDE_ON_DELETE;
        widget_set_icon_from_png(win, LDVAR(Luma_png));
        widget_set_title(win, "Luma Patchbay");
        win->func.expose_callback       = &PatchbayWindow::draw_cb;
        win->func.button_press_callback = &PatchbayWindow::press_cb;
        win->func.button_release_callback = &PatchbayWindow::release_cb;
        win->func.motion_callback       = &PatchbayWindow::motion_cb;
        win->func.key_press_callback    = &PatchbayWindow::key_cb;
        win->func.double_click_callback = &PatchbayWindow::dbl_cb;
        orig_event = win->event_callback;
        win->event_callback = &PatchbayWindow::event_cb;

        // the dock, first: the children of the window from here are its widgets
        if (build_dock) {
            int first = win->childlist ? win->childlist->elem : 0;
            build_dock(win, START_H - DOCK_H);
            int last = win->childlist ? win->childlist->elem : 0;
            for (int i = first; i < last; ++i) {
                Widget_t* c = win->childlist->childs[i];
                // stays where it is relative to the bottom edge, keeps its size
                c->scale.gravity = EASTWEST;
                dock_widgets.push_back(c);
            }
        }

        // context menu for the header of a Luma node
        menu = create_menu(win, 25);
        menu_add_item(menu, "Show / Hide GUI");
        menu_add_item(menu, "Close plugin");
        menu->func.button_release_callback = &PatchbayWindow::menu_cb;
        menu->parent_struct = this; // a pop-up can be a window of its own

        // context menu of the background
        bg_menu = create_menu(win, 25);
        menu_add_item(bg_menu, "Open Session...");
        menu_add_item(bg_menu, "Save Session");
        menu_add_item(bg_menu, "Save Session As...");
        menu_add_item(bg_menu, "Fit View");
        bg_menu->func.button_release_callback = &PatchbayWindow::bg_menu_cb;
        bg_menu->parent_struct = this;

        win->func.map_notify_callback   = &PatchbayWindow::map_cb;
        win->func.unmap_notify_callback = &PatchbayWindow::unmap_cb;

        notifier = std::thread([this]() {
            std::unique_lock<std::mutex> l(nmtx);
            while (!nstop) {
                // a model may also change without telling (needs_refresh)
                ncv.wait_for(l, std::chrono::milliseconds(200), [this]() { return npending || nstop; });
                if (nstop) break;
                if (!npending && !(pb && pb->needs_refresh())) continue;
                npending = false;
                l.unlock();
                if (win) {
                    expose_widget(win);
                    // the X thread sits in XNextEvent, a request from this
                    // thread stays in the output buffer without a flush
                    XFlush(win->app->dpy);
                }
                l.lock();
            }
        });

        // called from a JACK thread: only flag and wake the notifier
        pb->set_on_change([this]() {
            dirty.store(true);
            {
                std::lock_guard<std::mutex> l(nmtx);
                npending = true;
            }
            ncv.notify_one();
        });
    }

    // The patchbay a widget belongs to: the window, a menu of it, ... Several
    // patchbays can exist in a process (the plugin has one per instance).
    static PatchbayWindow* self(void* w_) {
        Widget_t* w = (Widget_t*)w_;
        for (int i = 0; w && i < 8; ++i) {
            if (w->flags & IS_WINDOW) return (PatchbayWindow*)w->parent_struct;
            w = (Widget_t*)w->parent;
        }
        return nullptr;
    }

    static void draw_cb(void* w, void*)  { if (auto* s = self(w)) s->draw((Widget_t*)w); }
    static void press_cb(void* w, void* e, void*)   { if (auto* s = self(w)) s->on_press((XButtonEvent*)e); }
    static void release_cb(void* w, void* e, void*) { if (auto* s = self(w)) s->on_release((XButtonEvent*)e); }
    static void motion_cb(void* w, void* e, void*)  { if (auto* s = self(w)) s->on_motion((XMotionEvent*)e); }
    static void key_cb(void* w, void* e, void*)     { if (auto* s = self(w)) s->on_key((XKeyEvent*)e); }
    static void dbl_cb(void* w, void* e, void*)     { if (auto* s = self(w)) s->on_double_click((XButtonEvent*)e); }
    static void menu_cb(void* w, void* item, void*) { if (auto* s = self(w)) s->on_menu(*(int*)item); }
    static void bg_menu_cb(void* w, void* item, void*) { if (auto* s = self(w)) s->on_bg_menu(*(int*)item); }
    static void map_cb(void* w, void*)   { if (auto* s = self(w)) s->shown = true; }
    static void unmap_cb(void* w, void*) { if (auto* s = self(w)) s->shown = false; }
    static void event_cb(void* w, void* ev, Xputty* main, void* ud) {
        XEvent* xev = (XEvent*)ev;
        PatchbayWindow* s = self(w);
        if (s && xev->type == ButtonPress &&
                (xev->xbutton.button == Button4 || xev->xbutton.button == Button5)) {
            s->on_wheel(&xev->xbutton);
            return;
        }
        if (orig_event) orig_event(w, ev, main, ud);
    }

    void redraw() { if (win) expose_widget(win); }

    void apply_dock() {
        for (auto* c : dock_widgets) {
            if (dock_on) widget_show_all(c);
            else         widget_hide(c);
        }
    }

    // height of the part of the window the graph is drawn in
    double canvas_h(const Widget_t* w) const { return w->height - (dock_visible() ? DOCK_H : 0); }

    void draw_dock_bg(cairo_t* cr, const Widget_t* w) {
        if (!dock_visible()) return;
        double y = canvas_h(w);
        cairo_set_source_rgb(cr, 0.145, 0.153, 0.169);
        cairo_rectangle(cr, 0, y, w->width, DOCK_H);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0.07, 0.07, 0.08);
        cairo_set_line_width(cr, 1.0);
        cairo_move_to(cr, 0, y + 0.5);
        cairo_line_to(cr, w->width, y + 0.5);
        cairo_stroke(cr);
    }

    /************************************************************
        graph -> nodes
    ************************************************************/
    static double text_w(cairo_t* cr, const std::string& s) {
        cairo_text_extents_t ext;
        cairo_text_extents(cr, s.c_str(), &ext);
        return ext.x_advance;
    }

    bool client_visible(const std::string& c) const {
        return show_all || c == "system" || snap.luma_clients.count(c);
    }

    void refresh() {
        snap = pb->snapshot();
        nodes.clear();
        node_of_port.clear();

        std::map<std::string, int> idx;
        for (auto& p : snap.ports) {
            if (!client_visible(p.client)) continue;
            std::string id = p.client;
            std::string title = p.client;
            Kind kind = Kind::Client;
            if (p.client == "system") {
                kind  = p.is_input ? Kind::Playback : Kind::Capture;
                id    = p.is_input ? "system:playback" : "system:capture";
                #ifndef ISPLUG
                title = p.is_input ? "System Playback" : "System Capture";
                #else
                title = p.is_input ? "Host Playback" : "Host Capture";
                #endif
            }
            auto it = idx.find(id);
            if (it == idx.end()) {
                Node n;
                n.id = id; n.title = title; n.kind = kind;
                n.luma = snap.luma_clients.count(p.client) > 0;
                auto lt = snap.latency.find(p.client);
                if (n.luma && lt != snap.latency.end()) n.latency = lt->second;
                nodes.push_back(n);
                it = idx.emplace(id, (int)nodes.size() - 1).first;
            }
            Node& n = nodes[it->second];
            (p.is_input ? n.in : n.out).push_back(&p);
            node_of_port[p.full] = it->second;
        }
        layout_dirty = true;
        hover_link = -1;
    }

    /************************************************************
        layout: size of the nodes, columns by signal flow
    ************************************************************/

    std::string latency_text(const Node& n) const {
        char b[64];
        if (snap.sample_rate)
            snprintf(b, sizeof(b), "latency %u smp / %.1f ms", n.latency, 1000.0 * n.latency / snap.sample_rate);
        else
            snprintf(b, sizeof(b), "latency %u smp", n.latency);
        return b;
    }

    void layout(cairo_t* cr) {
        if (!layout_dirty) return;
        layout_dirty = false;

        surface_set_font_from_ttf(cr, LDVAR_FONT(RobotoCondensedRegular_ttf),
                                      LDLEN_FONT(RobotoCondensedRegular_ttf));
        cairo_set_font_size(cr, 14);
        double max_w = 0;
        for (auto& n : nodes) {
            double wi = 0, wo = 0;
            for (auto* p : n.in)  wi = (std::max)(wi, text_w(cr, p->name));
            for (auto* p : n.out) wo = (std::max)(wo, text_w(cr, p->name));
            surface_set_font_from_ttf(cr, LDVAR_FONT(RobotoCondensedBold_ttf),
                                          LDLEN_FONT(RobotoCondensedBold_ttf));
            double wt = text_w(cr, n.title);
            surface_set_font_from_ttf(cr, LDVAR_FONT(RobotoCondensedRegular_ttf),
                                          LDLEN_FONT(RobotoCondensedRegular_ttf));
            n.w = (std::max)(wt + 2 * PAD + 18, wi + wo + 4 * PAD + 20);
            n.h = HEADER + ROW * (std::max)(n.in.size(), n.out.size()) + 8;
            if (n.latency) {            // a line for the latency below the ports
                cairo_set_font_size(cr, 12);
                n.w = (std::max)(n.w, text_w(cr, latency_text(n)) + 2 * PAD);
                cairo_set_font_size(cr, 14);
                n.h += LATROW;
            }
            max_w = (std::max)(max_w, n.w);
        }

        // layer = longest path from the capture node
        int N = (int)nodes.size();
        for (auto& n : nodes)
            n.layer = n.kind == Kind::Capture ? 0 : 1;
        for (int it = 0; it < N; ++it) {
            bool changed = false;
            for (auto& l : snap.links) {
                auto a = node_of_port.find(l.out), b = node_of_port.find(l.in);
                if (a == node_of_port.end() || b == node_of_port.end()) continue;
                Node& na = nodes[a->second];
                Node& nb = nodes[b->second];
                if (&na == &nb || nb.kind != Kind::Client) continue;
                if (na.layer + 1 > nb.layer && na.layer + 1 <= N) {
                    nb.layer = na.layer + 1;
                    changed = true;
                }
            }
            if (!changed) break;
        }
        int max_layer = 0;
        for (auto& n : nodes)
            if (n.kind != Kind::Playback) max_layer = (std::max)(max_layer, n.layer);
        for (auto& n : nodes)
            if (n.kind == Kind::Playback) n.layer = max_layer + 1;

        // positions: nodes moved by the user keep their place, all others
        // follow the signal flow (column = layer)
        std::vector<int> order(N);
        for (int i = 0; i < N; ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            return nodes[a].layer < nodes[b].layer;
        });
        std::map<int, double> cursor;
        double col_w = max_w + 70;
        for (int i : order) {
            Node& n = nodes[i];
            if (!user_pos_.count(n.id)) continue;
            double& c = cursor[n.layer];
            if (c == 0) c = TOPBAR + 20;
            c = (std::max)(c, pos_[n.id].second + n.h + 24);
        }
        for (int i : order) {
            Node& n = nodes[i];
            if (!user_pos_.count(n.id)) {
                double& c = cursor[n.layer];
                if (c == 0) c = TOPBAR + 20;
                pos_[n.id] = { 30 + n.layer * col_w, c };
                c += n.h + 24;
            }
            n.pos = &pos_[n.id];
        }
    }

    /************************************************************
        geometry helpers (all in world coordinates)
    ************************************************************/
    void set_mouse(double x, double y) {
        mx = x; my = y;
        wmx = (x - ox) / zoom;
        wmy = (y - oy) / zoom;
    }

    // scale and move the view so that the whole graph is visible
    void fit(double ww, double wh) {
        double minx = 1e9, miny = 1e9, maxx = -1e9, maxy = -1e9;
        for (auto& n : nodes) {
            if (!n.pos) continue;
            minx = (std::min)(minx, n.pos->first);
            miny = (std::min)(miny, n.pos->second);
            maxx = (std::max)(maxx, n.pos->first + n.w);
            maxy = (std::max)(maxy, n.pos->second + n.h);
        }
        if (minx > maxx) return;
        const double M = 24;
        double bw = maxx - minx, bh = maxy - miny;
        double availw = (std::max)(50.0, ww - 2 * M);
        double availh = (std::max)(50.0, wh - TOPBAR - 2 * M);
        zoom = (std::min)(1.0, (std::min)(availw / bw, availh / bh));
        zoom = (std::max)(0.2, zoom);
        ox = M - minx * zoom;
        oy = TOPBAR + M - miny * zoom;
    }
    static double port_y(const Node& n, size_t i) {
        return n.pos->second + HEADER + ROW * i + ROW / 2;
    }

    static void anchor(const Node& n, size_t i, bool output, double& x, double& y) {
        x = n.pos->first + (output ? n.w : 0);
        y = port_y(n, i);
    }

    bool find_anchor(const std::string& full, bool output, double& x, double& y) const {
        auto it = node_of_port.find(full);
        if (it == node_of_port.end()) return false;
        const Node& n = nodes[it->second];
        if (!n.pos) return false;
        const auto& v = output ? n.out : n.in;
        for (size_t i = 0; i < v.size(); ++i) {
            if (v[i]->full == full) { anchor(n, i, output, x, y); return true; }
        }
        return false;
    }

    static void bezier(double x0, double x1, double& c0x, double& c1x) {
        double dx = (std::max)(40.0, std::fabs(x1 - x0) * 0.5);
        c0x = x0 + dx;
        c1x = x1 - dx;
    }

    static double dist_to_cable(double x0, double y0, double x1, double y1, double px, double py) {
        double c0x, c1x;
        bezier(x0, x1, c0x, c1x);
        double best = 1e9;
        for (int i = 0; i <= 32; ++i) {
            double t = i / 32.0, u = 1 - t;
            double x = u*u*u*x0 + 3*u*u*t*c0x + 3*u*t*t*c1x + t*t*t*x1;
            double y = u*u*u*y0 + 3*u*u*t*y0  + 3*u*t*t*y1  + t*t*t*y1;
            best = (std::min)(best, std::hypot(x - px, y - py));
        }
        return best;
    }

    PortHit port_at(double x, double y) const {
        PortHit h;
        for (const auto& n : nodes) {
            if (!n.pos) continue;
            double nx = n.pos->first, ny = n.pos->second;
            if (y < ny + HEADER || y > ny + n.h) continue;
            if (x < nx - 9 || x > nx + n.w + 9) continue;
            bool output = x > nx + n.w / 2;
            const auto& v = output ? n.out : n.in;
            int i = (int)std::floor((y - (ny + HEADER)) / ROW);
            if (i < 0 || i >= (int)v.size()) continue;
            h.port = v[i];
            h.is_output = output;
            h.x = nx + (output ? n.w : 0);
            h.y = ny + HEADER + ROW * i + ROW / 2;
            return h;
        }
        return h;
    }

    int node_at(double x, double y) const {
        for (int i = (int)nodes.size() - 1; i >= 0; --i) {
            const Node& n = nodes[i];
            if (!n.pos) continue;
            double nx = n.pos->first, ny = n.pos->second;
            if (x >= nx && x <= nx + n.w && y >= ny && y <= ny + n.h) return i;
        }
        return -1;
    }

    int cable_at(double x, double y) const {
        int best = -1;
        double bd = 7 / zoom;
        for (size_t i = 0; i < snap.links.size(); ++i) {
            double x0, y0, x1, y1;
            if (!find_anchor(snap.links[i].out, true, x0, y0)) continue;
            if (!find_anchor(snap.links[i].in, false, x1, y1)) continue;
            double d = dist_to_cable(x0, y0, x1, y1, x, y);
            if (d < bd) { bd = d; best = (int)i; }
        }
        return best;
    }

    bool is_connected(std::string p) {
        for (size_t i = 0; i < snap.links.size(); ++i) {
            if (snap.links[i].out == p) return true;
            if (snap.links[i].in == p) return true;
        }
        return false;
    }

    static bool compatible(const PortHit& from, const PbPort* to, bool to_is_output) {
        return to && to_is_output != from.is_output && to->is_midi == from.port->is_midi;
    }

    /************************************************************
        drawing
    ************************************************************/
    static void rrect(cairo_t* cr, double x, double y, double w, double h, double r) {
        cairo_new_sub_path(cr);
        cairo_arc(cr, x + w - r, y + r,     r, -M_PI / 2, 0);
        cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
        cairo_arc(cr, x + r,     y + h - r, r, M_PI / 2, M_PI);
        cairo_arc(cr, x + r,     y + r,     r, M_PI, 3 * M_PI / 2);
        cairo_close_path(cr);
    }

    static void port_color(cairo_t* cr, bool midi, double a = 1.0) {
        if (midi) cairo_set_source_rgba(cr, 0.98, 0.62, 0.28, a);
        else      cairo_set_source_rgba(cr, 0.36, 0.72, 0.98, a);
    }

    void draw_cable(cairo_t* cr, double x0, double y0, double x1, double y1,
                    bool midi, bool hot, double alpha = 0.85) {
        double c0x, c1x;
        bezier(x0, x1, c0x, c1x);
        cairo_new_path(cr);
        cairo_move_to(cr, x0, y0);
        cairo_curve_to(cr, c0x, y0, c1x, y1, x1, y1);
        if (hot) {
            cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
            cairo_set_line_width(cr, 3.2);
        } else {
            port_color(cr, midi, alpha);
            cairo_set_line_width(cr, 2.0);
        }
        cairo_stroke(cr);
    }

    void draw(Widget_t* w) {
        cairo_t* cr = w->crb;
        cairo_set_source_rgb(cr, 0.117, 0.121, 0.133);
        cairo_paint(cr);

        if (dirty.exchange(false) || (pb && pb->needs_refresh())) refresh();
        widget_set_font_from_ttf(w, LDVAR_FONT(RobotoCondensedRegular_ttf),
                                    LDLEN_FONT(RobotoCondensedRegular_ttf));

        cairo_set_font_size(cr, 14);

        if (!(pb && pb->is_open())) {
            cairo_set_source_rgb(cr, 0.85, 0.85, 0.85);
            const char* msg = "Not connected - click to retry";
            cairo_move_to(cr, (w->width - text_w(cr, msg)) / 2, canvas_h(w) / 2);
            cairo_text_path (cr, msg);
            cairo_fill (cr);
            draw_dock_bg(cr, w);
            return;
        }

        layout(cr);
        if (auto_fit) fit(w->width, canvas_h(w));

        // graph content in world coordinates
        cairo_save(cr);
        cairo_translate(cr, ox, oy);
        cairo_scale(cr, zoom, zoom);

        // cables below the nodes
        cairo_save(cr);
        for (size_t i = 0; i < snap.links.size(); ++i) {
            double x0, y0, x1, y1;
            if (!find_anchor(snap.links[i].out, true, x0, y0)) continue;
            if (!find_anchor(snap.links[i].in, false, x1, y1)) continue;
            draw_cable(cr, x0, y0, x1, y1, snap.links[i].midi, (int)i == hover_link);
        }
        cairo_restore(cr);

        // nodes
        for (const auto& n : nodes) {
            if (!n.pos) continue;
            double x = n.pos->first, y = n.pos->second;

            rrect(cr, x, y, n.w, n.h, 6);
            cairo_set_source_rgb(cr, 0.188, 0.196, 0.220);
            cairo_fill_preserve(cr);
            cairo_set_source_rgb(cr, 0.07, 0.07, 0.08);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);

            cairo_save(cr);
            rrect(cr, x, y, n.w, n.h, 6);
            cairo_clip(cr);
            if (n.luma)                 cairo_set_source_rgb(cr, 0.16, 0.38, 0.55);
            else if (n.kind != Kind::Client) cairo_set_source_rgb(cr, 0.30, 0.33, 0.37);
            else                        cairo_set_source_rgb(cr, 0.28, 0.28, 0.32);
            cairo_rectangle(cr, x, y, n.w, HEADER);
            cairo_fill(cr);
            cairo_restore(cr);

            widget_set_font_from_ttf(w, LDVAR_FONT(RobotoCondensedBold_ttf),
                                        LDLEN_FONT(RobotoCondensedBold_ttf));
            cairo_set_source_rgb(cr, 0.95, 0.95, 0.95);
            cairo_move_to(cr, x + PAD, y + 15);
            cairo_text_path (cr, n.title.c_str());
            cairo_fill (cr);
            widget_set_font_from_ttf(w, LDVAR_FONT(RobotoCondensedRegular_ttf),
                                        LDLEN_FONT(RobotoCondensedRegular_ttf));

            // GUI indicator: filled = plugin GUI visible, ring = hidden
            if (n.luma) {
                int st = actions->ui_state(n.id);
                if (st >= 0) {
                    cairo_new_path(cr);     // drop the current point left by show_text
                    cairo_arc(cr, x + n.w - 12, y + HEADER / 2, 4, 0, 2 * M_PI);
                    cairo_set_source_rgba(cr, 1, 1, 1, 0.9);
                    if (st == 1) {
                        cairo_fill(cr);
                    } else {
                        cairo_set_line_width(cr, 1.3);
                        cairo_stroke(cr);
                    }
                }
            }

            if (n.latency) {
                cairo_set_font_size(cr, 12);
                cairo_set_source_rgb(cr, 0.62, 0.68, 0.74);
                cairo_move_to(cr, x + PAD, y + n.h - 6);
                cairo_text_path (cr, latency_text(n).c_str());
                cairo_fill (cr);
                cairo_set_font_size(cr, 14);
            }

            for (int side = 0; side < 2; ++side) {
                bool output = side == 1;
                const auto& v = output ? n.out : n.in;
                for (size_t i = 0; i < v.size(); ++i) {
                    double px, py;
                    anchor(n, i, output, px, py);

                    bool target = drag == Drag::Link && compatible(link_from, v[i], output);
                    bool hot = target && std::hypot(wmx - px, wmy - py) < 12;
                    bool connected = is_connected(v[i]->full);

                    port_color(cr, v[i]->is_midi);
                    cairo_arc(cr, px, py, hot ? 6.5 : 4.5, 0, 2 * M_PI);
                    connected ? cairo_fill(cr) : cairo_stroke(cr);
                    if (hot) {
                        cairo_arc(cr, px, py, 8, 0, 2 * M_PI);
                        cairo_set_source_rgb(cr, 1, 1, 1);
                        cairo_set_line_width(cr, 1.5);
                        cairo_stroke(cr);
                    }

                    cairo_set_source_rgb(cr, 0.88, 0.88, 0.88);
                    if (output) {
                        double tw = text_w(cr, v[i]->name);
                        cairo_move_to(cr, px - 10 - tw, py + 4);
                    } else {
                        cairo_move_to(cr, px + 10, py + 4);
                    }
                    cairo_text_path (cr, v[i]->name.c_str());
                    cairo_fill (cr);
                }
            }
        }

        // cable being dragged
        if (drag == Drag::Link && link_from.port) {
            bool out = link_from.is_output;
            PortHit t = port_at(wmx, wmy);
            double ex = wmx, ey = wmy;
            if (compatible(link_from, t.port, t.is_output)) { ex = t.x; ey = t.y; }
            if (out) draw_cable(cr, link_from.x, link_from.y, ex, ey, link_from.port->is_midi, false, 0.6);
            else     draw_cable(cr, ex, ey, link_from.x, link_from.y, link_from.port->is_midi, false, 0.6);
        }

        cairo_restore(cr);   // back to screen coordinates

        // top bar + hints
        cairo_set_source_rgba(cr, 0.117, 0.121, 0.133, 0.92);
        cairo_rectangle(cr, 0, 0, w->width, TOPBAR);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 0.85, 0.85, 0.85);
        #ifndef ISPLUG
        std::string tb = std::string(show_all ? "[x]" : "[ ]") + " show all JACK clients  (A)";
        cairo_move_to(cr, 12, 18);
        cairo_text_path (cr, tb.c_str());
        cairo_fill (cr);
        #endif
        if (!dock_widgets.empty()) {
            std::string pt = std::string(dock_on ? "[x]" : "[ ]") + " plugins  (P)";
            cairo_move_to(cr, TB_DOCK_X, 18);
            cairo_text_path (cr, pt.c_str());
            cairo_fill (cr);
        }

        #ifndef ISPLUG
        // sample rate and block size of the engine (the host decides in the plugin)
        if (snap.sample_rate && snap.buffer_size) {
            const bool over = snap.block_limit && snap.buffer_size > snap.block_limit;
            char b[96];
            snprintf(b, sizeof(b), "%u Hz  |  %u smp  |  %.1f ms", snap.sample_rate,
                     snap.buffer_size, 1000.0 * snap.buffer_size / snap.sample_rate);
            std::string et = b;
            // more frames per cycle than the plugins were told at load: show it
            if (over) et += "  |  plugins: max " + std::to_string(snap.block_limit);
            if (over) cairo_set_source_rgb(cr, 0.98, 0.62, 0.28);
            else      cairo_set_source_rgb(cr, 0.62, 0.68, 0.74);
            cairo_move_to(cr, w->width - text_w(cr, et) - 12, 18);
            cairo_text_path (cr, et.c_str());
            cairo_fill (cr);
        }
        #endif

        cairo_set_source_rgb(cr, 0.55, 0.57, 0.60);
        const char* hint = "drag port to port: connect  |  right click cable: disconnect  |  double click header: show/hide GUI  |  right click header: menu  |  wheel: zoom  |  R: fit view";
        cairo_move_to(cr, 12, canvas_h(w) - 10);
        cairo_text_path (cr, hint);
        cairo_fill (cr);

        if (nodes.empty() || !has_luma()) {
            cairo_set_source_rgb(cr, 0.7, 0.7, 0.7);
            const char* msg = "No Luma clients - load a plugin first";
            cairo_move_to(cr, (w->width - text_w(cr, msg)) / 2, canvas_h(w) / 2);
            cairo_text_path (cr, msg);
            cairo_fill (cr);
        }
        draw_dock_bg(cr, w);
    }

    bool has_luma() const {
        for (auto& n : nodes) if (n.luma) return true;
        return false;
    }

    /************************************************************
        events
    ************************************************************/
    void on_wheel(XButtonEvent* e) {
        set_mouse(e->x, e->y);
        if (!(pb && pb->is_open())) return;
        double nz = zoom * ((e->button == Button4) ? 1.15 : 1.0 / 1.15);
        zoom = (std::max)(0.2, (std::min)(3.0, nz));
        ox = mx - wmx * zoom; // keep the point under the cursor
        oy = my - wmy * zoom;
        auto_fit = false;
        redraw();
    }

    void reset_view() {
        for (auto& n : nodes) n.pos = nullptr;
        pos_.clear();
        user_pos_.clear();
        auto_fit = true;
        zoom = 1.0;
        ox = oy = 0;
        layout_dirty = true;
    }

    void on_bg_menu(int item) {
        if (item == 3) { reset_view(); redraw(); }
        else if (on_session_action) on_session_action(item, win);
    }

    // the menu of a node: one for every set of entries, made when first used
    Widget_t* node_menu(const std::string& id) {
        menu_layouts = actions->layouts(id);
        if (menu_layouts.empty()) return menu;
        const std::string current = actions->layout(id);
        std::string key = current;
        for (const auto& l : menu_layouts) key += " " + l;
        Widget_t*& m = layout_menus[key];
        if (!m) {
            m = create_menu(win, 25);
            menu_add_item(m, "Show / Hide GUI");
            menu_add_item(m, "Close plugin");
            for (const auto& l : menu_layouts) {
                const size_t slash = l.find('/');
                const std::string text = l.substr(0, slash) + " in / " + l.substr(slash + 1) + " out"
                                       + (l == current ? "  (active)" : "");
                std::string& label = menu_texts[text];  // libxputty keeps the pointer
                label = text;
                menu_add_item(m, label.c_str());
            }
            m->func.button_release_callback = &PatchbayWindow::menu_cb;
            m->parent_struct = this;
        }
        return m;
    }

    void on_menu(int item) {
        if (menu_node.empty()) return;
        std::string id = menu_node;
        menu_node.clear();
        if (item == 0)
            actions->toggle_ui(id);
        else if (item == 1) {
            if (actions->ui_state(id))
                actions->toggle_ui(id);
            actions->close_host(id);
        }
        else if (item - 2 < (int)menu_layouts.size() && on_layout)
            on_layout(id, menu_layouts[item - 2]);
        redraw();
    }

    // libxputty reports a quick second click only here, the release
    // callback is not called for it
    void on_double_click(XButtonEvent* e) {
        set_mouse(e->x, e->y);
        std::string id;
        if (drag == Drag::Node && !node_moved &&
                std::hypot(mx - press_x, my - press_y) < 4 &&
                drag_node >= 0 && drag_node < (int)nodes.size()) {
            const Node& n = nodes[drag_node];
            if (n.pos && node_at(wmx, wmy) == drag_node && wmy < n.pos->second + HEADER)
                id = n.id;
        }
        on_release(e); // finish whatever the press started
        if (!id.empty() && actions->toggle_ui(id)) redraw();
    }

    void on_press(XButtonEvent* e) {
        set_mouse(e->x, e->y);
        press_x = mx; press_y = my;

        if (!(pb && pb->is_open())) {
            if (e->button == Button1 && pb->open()) { dirty.store(true); }
            redraw();
            return;
        }

        if (e->button == Button3) {
            // header of a Luma node: the context menu opens on release
            if (header_node_at(wmx, wmy) >= 0) return;
            int i = cable_at(wmx, wmy);
            if (i >= 0) {
                pb->disconnect(snap.links[i].out, snap.links[i].in);
                dirty.store(true);
                show_pop = false;
                redraw();
            }
            return;
        }

        if (e->button != Button1 && e->button != Button2) return;

        if (my < TOPBAR && mx < TB_DOCK_X - 10) {
            show_all = !show_all;
            dirty.store(true);
            redraw();
            return;
        }
        if (my < TOPBAR && mx >= TB_DOCK_X - 10 && mx < TB_DOCK_X + 130 && !dock_widgets.empty()) {
            toggle_dock();
            return;
        }

        PortHit h = port_at(wmx, wmy);
        if (h.port && e->button == Button1) {
            drag = Drag::Link;
            link_from = h;
        } else {
            int n = node_at(wmx, wmy);
            if (n >= 0 && e->button == Button1) {
                drag = Drag::Node;
                drag_node = n;
                node_moved = false;
                drag_x = wmx - nodes[n].pos->first;
                drag_y = wmy - nodes[n].pos->second;
            } else {
                auto_fit = false;
                drag = Drag::Pan;
                drag_x = mx - ox;
                drag_y = my - oy;
            }
        }
        redraw();
    }

    // index of the Luma node whose header is at the world position, or -1
    int header_node_at(double x, double y) const {
        int n = node_at(x, y);
        if (n >= 0 && nodes[n].luma && nodes[n].pos && y < nodes[n].pos->second + HEADER)
            return n;
        return -1;
    }

    void on_release(XButtonEvent* e) {
        set_mouse(e->x, e->y);
        if (e->button == Button3) {
            if (!show_pop) {
                show_pop = true;
                return;
            }
            // libxputty pop-up menus have to be opened on button release,
            // opened on press the main loop would close them right away
            bool open = pb && pb->is_open();
            int n = open ? header_node_at(wmx, wmy) : -1;
            if (n >= 0) {
                menu_node = nodes[n].id;
                Widget_t* m = node_menu(menu_node);     // fills menu_layouts
                contex_menu_show(win, m, 2 + (int)menu_layouts.size(), e);
            } else if (!open || cable_at(wmx, wmy) < 0) {
                contex_menu_show(win, bg_menu, 4, e);
            }
            return;
        }
        if (drag == Drag::Link && link_from.port) {
            PortHit t = port_at(wmx, wmy);
            if (compatible(link_from, t.port, t.is_output)) {
                const std::string& out = link_from.is_output ? link_from.port->full : t.port->full;
                const std::string& in  = link_from.is_output ? t.port->full : link_from.port->full;
                pb->connect(out, in);
                dirty.store(true);
            }
        }
        drag = Drag::Idle;
        drag_node = -1;
        link_from = PortHit();
        redraw();
    }

    void on_motion(XMotionEvent* e) {
        set_mouse(e->x, e->y);
        switch (drag) {
            case Drag::Node:
                if (drag_node >= 0 && drag_node < (int)nodes.size() && nodes[drag_node].pos) {
                    if (!node_moved) {
                        if (std::hypot(mx - press_x, my - press_y) < 4) break;
                        node_moved = true; // a real drag, not a click
                        user_pos_.insert(nodes[drag_node].id);
                        auto_fit = false;
                    }
                    nodes[drag_node].pos->first  = wmx - drag_x;
                    nodes[drag_node].pos->second = wmy - drag_y;
                }
                break;
            case Drag::Pan:
                ox = mx - drag_x;
                oy = my - drag_y;
                break;
            case Drag::Link:
                break;
            case Drag::Idle: {
                int h = cable_at(wmx, wmy);
                if (h == hover_link) return;
                hover_link = h;
                break;
            }
        }
        redraw();
    }

    void on_key(XKeyEvent* e) {
        KeySym k = XLookupKeysym(e, 0);
        if (k == XK_a || k == XK_A) {
            show_all = !show_all;
            dirty.store(true);
        } else if (k == XK_r || k == XK_R) {
            reset_view();
        } else if ((k == XK_p || k == XK_P) && !dock_widgets.empty()) {
            toggle_dock();
            return;
        } else if (k == XK_Escape) {
            if (!main_win_) widget_hide(win);
            return;
        }
        redraw();
    }
};
