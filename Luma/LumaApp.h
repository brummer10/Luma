/*
 * LumaApp.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

/****************************************************************
    LumaApp.h - what the standalone Luma and the plugin share:
        the hosts, the patchbay with its dock, the sessions.

        Everything that was global in main.cpp is a member here,
        so a process can run several of them (a plugin can be
        instantiated several times in one host).

        The driver is not part of it: the standalone starts a JACK
        client for the internal graph, the plugin is driven by the
        host. The owner makes the graph and gives it to attach().
****************************************************************/

#include "MultiHost.hpp"
#ifndef ISPLUG
#include "JackEngine.hpp"
#endif
#include "InternalEngine.hpp"

#include "SessionManager.h"
#include "SilentUiBackend.hpp"
#ifndef NOGUI
#include "XputtyUiBackend.cpp"
#include "StubGuiBackend.cpp"
#include "InternalUiBackend.cpp"
#if defined(HAVE_GTK2)
#include "GTK2UiBackend.cpp"
#endif
#endif

#include "xwidgets.h"
#include "xmessage-dialog.h"
#include "TextEntry.h"
#include "PatchbayWindow.h"
#include "InternalPatchbay.h"
#include <memory>
#include <vector>
#include <string>
#include <map>
#include <mutex>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <atomic>
#include <iostream>
#include <filesystem>

#include "Draw.cc"

class LumaApp {
public:
    // The registry of the plugins of this application. Declared first: it is
    // destroyed last, the hosts remove themselves from it when they close.
    HostActions actions;
    MultiHost mh;
    PatchbayWindow patchbay;
    // internal engine: one client with a graph, null = one JACK client per plugin
    std::shared_ptr<InternalGraph> graph;
    SessionManager session;
    std::atomic<bool> session_busy{false};      // a session is loaded, plugins come and go
    Xputty* app = nullptr;
    LV2Host* cur_host = nullptr;
    LV2Host scanner;                            // plugin and preset scan

    // standalone only: the main window, and the invisible first window when
    // Luma is started with plugins on the command line (libxputty ends the
    // application when the first window gets closed, the window X of a plugin
    // GUI should only hide the GUI)
    Widget_t* main_win = nullptr;
    Widget_t* anchor = nullptr;
    bool standalone = true;                     // false: a plugin, the host ends the application
    bool gui = true;                            // false: no display, the plugins have no GUI
    bool hide_plugin_guis = false;              // the GUIs of the plugins of a session stay hidden

    std::vector<InfoPair> all_plugins;
    std::vector<InfoPair> filtered_plugins;
    std::vector<InfoPair> current_presets;
    std::string find_uri;

    LumaApp() {
        reg_mtx();      // see reg()
        reg();
    }
    LumaApp(const LumaApp&) = delete;
    LumaApp& operator=(const LumaApp&) = delete;

    ~LumaApp() {
        std::lock_guard<std::mutex> l(reg_mtx());
        for (auto it = reg().begin(); it != reg().end();) {
            if (it->second == this) it = reg().erase(it);
            else ++it;
        }
        for (int i = 0; i < dock_list_size; ++i) delete[] dock_list[i];
        delete[] dock_list;
    }

    // The application is ready to load plugins: scan them, set up the session.
    // g: the graph (null: one JACK client per plugin)
    void attach(Xputty* a, std::shared_ptr<InternalGraph> g) {
        app = a;
        graph = std::move(g);
        patchbay.actions = &actions;
        session.actions = &actions;
        if (graph) patchbay.set_model(std::make_unique<InternalPatchbay>(graph));

        all_plugins = scanner.find_plugin_matches("");
        filtered_plugins = all_plugins;

        session.engine = graph ? "internal" : "jack";
        session.busy = [this](bool b) { session_busy.store(b); };
        session.load_plugin = [this](const SessionPlugin& p) -> std::string {
            if (!loadPluginByUri(p.uri, app, !p.gui || hide_plugin_guis, &p) || !cur_host) return "";
            return cur_host->getInstanceName();
        };
        session.model = [this]() { return patchbay.ensure_model(); };
        session.get_view = [this]() { return patchbay.view_state(); };
        session.set_view = [this](const PbView& v) {
            patchbay.set_view_state(v);
            if (!standalone) return;            // a plugin: the host opens the editor
            if (v.open || patchbay.is_main_window()) patchbay.show(app);
            else patchbay.hide();
        };
        patchbay.build_dock = [this](Widget_t* parent, int dock_y) { build_dock(parent, dock_y); };
        patchbay.on_session_action = [this](int action, Widget_t* parent) {
            if (action == 0) session_open_dialog(parent);
            else if (action == 1) session_save(parent);
            else if (action == 2) session_save_as_dialog(parent);
        };
    }

    // the window the application ends with
    Widget_t* top_window() {
        return main_win ? main_win : (anchor ? anchor : patchbay.widget());
    }

    // The application a widget belongs to (a button of the dock, the parent of a
    // dialog, ...): found by the top level window it sits in.
    static LumaApp* of(void* w_) {
        Widget_t* w = (Widget_t*)w_;
        for (int i = 0; w && i < 8; ++i) {
            if (w->flags & IS_WINDOW) {
                std::lock_guard<std::mutex> l(reg_mtx());
                auto it = reg().find(w);
                return it == reg().end() ? nullptr : it->second;
            }
            w = (Widget_t*)w->parent;
        }
        return nullptr;
    }

    // a top level window of this application (main window, patchbay)
    void register_top(Widget_t* w) {
        std::lock_guard<std::mutex> l(reg_mtx());
        reg()[w] = this;
    }

    /************************************************************
        loading plugins
    ************************************************************/

    // filter plugins by name or uri
    void filterPlugins(const std::string& search) {
        filter_into(filtered_plugins, search);
    }

    void set_exit_on_close(bool v) {
        cur_host->set_exit_on_close(v);
    }

    bool loadPluginByUri(std::string uri, Xputty *xapp, bool start_hidden = false,
                         const SessionPlugin* saved = nullptr) {
        cur_host = nullptr;
        cur_host = mh.create_instance();
        cur_host->setHostActions(&actions);
        if (graph) cur_host->set_engine(std::make_unique<InternalEngine>(graph));
        #ifndef ISPLUG
        else cur_host->set_engine(std::make_unique<JackEngine>());
        #endif
        cur_host->set_resource(xapp);
        cur_host->setStartHidden(start_hidden);
        if (saved && saved->has_window)
            cur_host->setStartGeometry(saved->win_x, saved->win_y, saved->win_w, saved->win_h);
        // no display, in a plugin: no console that reads the stdin of the host
        if (!gui && !standalone) cur_host->replaceNoGuiBackend(std::make_shared<SilentUiBackend>());
        #ifndef NOGUI
        if (gui) {
        cur_host->replaceNoGuiBackend(std::make_shared<InternalUiBackend>());
        cur_host->register_ui_backend(std::make_shared<XputtyUiBackend>());
        //cur_host->register_ui_backend(std::make_shared<StubGuiBackend>());
        #if defined(HAVE_GTK2)
        cur_host->register_ui_backend(std::make_shared<Gtk2UiBackend>());
        #endif
        }
        #endif
        if (!cur_host->init(uri.c_str())) {
            fprintf(stderr, "Failed to init plugin\n");
            return false;
        }
        if (cur_host->initUi()) cur_host->setRun();
        return true;
    }

    std::string& loadPluginByNameOrUri(std::string name, Xputty *xapp) {
        filterPlugins(name);
        find_uri.clear();
        if (filtered_plugins.size() == 1) {
            find_uri = filtered_plugins[0].uri;
            loadPluginByUri(find_uri, xapp);
        }
        return find_uri;
    }

    void loadPresetByNameOrUri(const std::string uri_, const std::string name_) {
        std::string needle = name_;
        std::transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
        current_presets = scanner.get_presets(uri_.c_str());
        for (auto& p : current_presets) {
            std::string label = p.label;
            std::string uri = p.uri;
            std::transform(label.begin(), label.end(), label.begin(), ::tolower);
            std::transform(uri.begin(), uri.end(), uri.begin(), ::tolower);
            if ((needle.empty() || label.find(needle) != std::string::npos) ||
                    (needle.empty() || uri.find(needle) != std::string::npos)) {
                cur_host->applyPreset(p.uri, p.label);
                break;
            }
        }
    }

    /************************************************************
        Session: save and load with the dialogs of libxputty
    ************************************************************/

    // The text of a dialog is a single line
    void session_dialog(Widget_t* parent, bool error, const std::string& text) {
        if (parent)
            open_message_dialog(parent, error ? ERROR_BOX : INFO_BOX, "Session", text.c_str(), nullptr);
    }

    void session_message(Widget_t* parent, bool error, const std::string& text) {
        std::cerr << (error ? "Session error: " : "Session: ") << text << "\n";
        session_dialog(parent, error, text);
    }

    void session_title() {
        std::string name;
        if (!session.path().empty())
            name = " - " + std::filesystem::path(session.path()).filename().string();
        if (main_win) widget_set_title(main_win, ("Luma LV2 Host" + name).c_str());
        patchbay.set_title(("Luma Patchbay" + name).c_str());
    }

    bool session_save_to(const std::string& dir, Widget_t* parent) {
        std::string err;
        if (!session.save(dir, err)) {
            session_message(parent, true, "Can't save the session: " + err);
            return false;
        }
        session_title();
        std::cout << "Session saved to " << session.path() << "\n";
        return true;
    }

    bool session_load_from(const std::string& dir, Widget_t* parent) {
        std::vector<std::string> warnings;
        std::string err;
        if (!session.load(dir, warnings, err)) {
            session_message(parent, true, "Can't load the session: " + err);
            return false;
        }
        session_title();
        if (!warnings.empty()) {
            std::cerr << "Session loaded with problems:\n";
            for (auto& w : warnings) std::cerr << "  - " << w << "\n";
            std::string first = warnings[0];
            if (first.size() > 80) first = first.substr(0, 77) + "...";
            std::string text = "Session loaded with " + std::to_string(warnings.size()) +
                               (warnings.size() == 1 ? " problem: " : " problems: ") + first;
            if (warnings.size() > 1) text += " (see the console for the others)";
            session_dialog(parent, false, text);
        }
        return true;
    }

    // where the dialogs start
    const char* session_dialog_start() {
        if (!session.path().empty())
            dialog_start = std::filesystem::path(session.path()).parent_path().string();
        else {
            const char* home = getenv("HOME");
            dialog_start = home ? home : "/";
        }
        return dialog_start.c_str();
    }

    static void session_open_response(void* w_, void* user_data) {
        if (!user_data) return; // canceled
        LumaApp* a = of(w_);
        const char* dir = *(char**)user_data;
        if (a && dir && *dir) a->session_load_from(dir, a->dialog_parent());
    }

    static void session_save_response(void* w_, void* user_data) {
        if (!user_data) return;
        LumaApp* a = of(w_);
        const char* dir = *(char**)user_data;
        if (a && dir && *dir) a->session_save_to(dir, a->dialog_parent());
    }

    // the parent of the messages: the main window if there is one
    Widget_t* dialog_parent() { return main_win; }

    void session_open_dialog(Widget_t* parent) {
        parent->func.dialog_callback = session_open_response;
        open_directory_dialog(parent, session_dialog_start(), nullptr);
    }

    void session_save_as_dialog(Widget_t* parent) {
        parent->func.dialog_callback = session_save_response;
        save_file_dialog(parent, session_dialog_start(), nullptr);
    }

    void session_save(Widget_t* parent) {
        if (session.path().empty()) session_save_as_dialog(parent);
        else session_save_to(session.path(), parent);
    }

    /************************************************************
        The dock of the patchbay window: plugin list with search,
        the session buttons.
    ************************************************************/

    void build_dock(Widget_t* parent, int dy) {
        register_top(parent);
        TextEntry tx;
        set_widget_color(parent, (Color_state)0, (Color_mod)1, 0.145f, 0.153f, 0.169f, 1.0f);
        set_widget_color(parent, (Color_state)2, (Color_mod)1, 0.117f, 0.121f, 0.133f, 1.0f);

        dock_entry = tx.addTextEntry(parent, "", 10, dy + 8, 300, 26);
        dock_entry->private_struct = this;
        dock_entry_key = dock_entry->func.key_press_callback;
        dock_entry->func.key_press_callback = dock_entry_key_callback;
        dock_entry->func.value_changed_callback = dock_search_callback;

        dock_view = add_listview(parent, "", 10, dy + 40, 300, 145);
        dock_view->private_struct = this;
        set_widget_color(dock_view->childlist->childs[0],
            (Color_state)0, (Color_mod)2, 0.102f, 0.106f, 0.118f, 1.0f);
        set_widget_color(dock_view->childlist->childs[0],
            (Color_state)0, (Color_mod)3, 0.902f, 0.902f, 0.902f, 1.0f);
        set_widget_color(dock_view->childlist->childs[0],
            (Color_state)0, (Color_mod)5, 0.188f, 0.196f, 0.220f, 1.0f);
        listview_set_scale_factor(dock_view, 0.24);
        dock_lrelease = dock_view->func.button_release_callback;
        dock_view->func.button_release_callback = dock_check_presets;
        dock_view->func.double_click_callback = dock_load_click;
        dock_menu = create_menu(dock_view, 25);
        dock_menu->private_struct = this;
        dock_menu->func.button_release_callback = dock_load_preset;
        register_top(dock_menu); // a pop-up can be a window of its own

        dock_button(parent, "Load Plugin",      330, dy + 8,   140, 30, dock_load_button);
        dock_button(parent, "Open Session",     330, dy + 46,  140, 30, dock_open_session_button);
        dock_button(parent, "Save Session",     330, dy + 84,  140, 30, dock_save_button);
        dock_button(parent, "Save Session As",  330, dy + 122, 140, 30, dock_save_as_button);
        dock_button(parent, "Fit View",         480, dy + 8,   110, 30, dock_fit_button);
        dock_button(parent, "Hide Dock",        480, dy + 46,  110, 30, dock_hide_button);
        // the host ends a plugin, not the plugin itself
        if (standalone)
            dock_button(parent, "Quit",         480, dy + 122, 110, 30, dock_quit_button);

        dock_filtered = all_plugins;
        dock_fill_list();
    }

private:
    Widget_t* dock_view = nullptr;
    Widget_t* dock_entry = nullptr;
    Widget_t* dock_menu = nullptr;
    std::vector<InfoPair> dock_filtered;
    std::vector<InfoPair> dock_presets;
    char** dock_list = nullptr;
    int dock_list_size = 0;
    evfunc dock_lrelease = nullptr;
    evfunc dock_entry_key = nullptr;
    std::string dialog_start;

    // The registry of the top level windows. A function local static is destroyed
    // in the reverse order of its construction. The constructor of LumaApp uses
    // both once, so they are complete before a global LumaApp (the standalone) is
    // and are destroyed after it: its destructor can still use them.
    static std::mutex& reg_mtx() { static std::mutex m; return m; }
    static std::map<Widget_t*, LumaApp*>& reg() { static std::map<Widget_t*, LumaApp*> r; return r; }

    void filter_into(std::vector<InfoPair>& out, const std::string& search) {
        out.clear();
        std::string needle = search;
        std::transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
        for (auto& p : all_plugins) {
            std::string label = p.label;
            std::string uri = p.uri;
            std::transform(label.begin(), label.end(), label.begin(), ::tolower);
            std::transform(uri.begin(), uri.end(), uri.begin(), ::tolower);
            if (needle.empty() || label.find(needle) != std::string::npos ||
                    uri.find(needle) != std::string::npos)
                out.push_back(p);
        }
    }

    void dock_fill_list() {
        if (!dock_view) return;
        listview_remove_list(dock_view);
        for (int i = 0; i < dock_list_size; ++i) delete[] dock_list[i];
        delete[] dock_list;
        dock_list = nullptr;

        size_t n = dock_filtered.size();
        dock_list_size = (int)n;
        dock_list = new char*[n + 1];
        for (size_t i = 0; i < n; ++i) {
            dock_list[i] = new char[dock_filtered[i].label.size() + 1];
            std::strcpy(dock_list[i], dock_filtered[i].label.c_str());
        }
        dock_list[n] = nullptr;
        listview_set_list(dock_view, dock_list, dock_list_size);
        expose_widget(dock_view);
    }

    void dock_filter(const std::string& search) {
        filter_into(dock_filtered, search);
        dock_fill_list();
        widget_show_all(dock_view);
    }

    bool dock_load() {
        int index = dock_view ? (int)adj_get_value(dock_view->adj) : -1;
        if (index < 0 || index >= (int)dock_filtered.size()) {
            fprintf(stderr, "No plugin selected\n");
            return false;
        }
        if (!app || !loadPluginByUri(dock_filtered[index].uri, app)) {
            fprintf(stderr, "Failed to load plugin\n");
            return false;
        }
        return true;
    }

    static void dock_search_callback(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        std::string txt = w->input_label;
        if (!txt.empty()) txt.pop_back(); // the cursor
        a->dock_filter(txt);
    }

    // Return in the search box loads the selected plugin
    static void dock_entry_key_callback(void* w_, void* key_, void* user_data) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        XKeyEvent* k = (XKeyEvent*)key_;
        KeySym ks = XLookupKeysym(k, 0);
        if (ks == XK_Return || ks == XK_KP_Enter) {
            a->dock_load();
            return;
        }
        if (a->dock_entry_key) a->dock_entry_key(w, key_, user_data);
    }

    // pop up a menu to select the preset to load
    static void dock_check_presets(void *w_, void* button_, void* user_data) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        if (a->dock_lrelease) a->dock_lrelease(w_, button_, user_data);
        XButtonEvent *xbutton = (XButtonEvent*)button_;
        if (xbutton->button != Button1) return;
        int index = (int)adj_get_value(a->dock_view->adj);
        if (index < 0 || index >= (int)a->dock_filtered.size()) return;
        a->dock_presets = a->scanner.get_presets(a->dock_filtered[index].uri.c_str());
        if (a->dock_presets.empty()) return;
        Widget_t *view_port = a->dock_menu->childlist->childs[0];
        for (int i = view_port->childlist->elem; i > -1; i--)
            menu_remove_item(a->dock_menu, view_port->childlist->childs[i]);
        for (auto& p : a->dock_presets) menu_add_item(a->dock_menu, p.label.c_str());
        contex_menu_show(w, a->dock_menu, 12, xbutton);
    }

    static void dock_load_preset(void* w_, void* item_, void* ) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a || !a->dock_load()) return;
        int index = *(int*)item_;
        if (index < 0 || index >= (int)a->dock_presets.size()) return;
        a->cur_host->applyPreset(a->dock_presets[index].uri, a->dock_presets[index].label);
    }

    static bool dock_pressed(void* w_) {
        Widget_t *w = (Widget_t*)w_;
        return (w->flags & HAS_POINTER) && !adj_get_value(w->adj);
    }
    static void dock_load_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        if (dock_pressed(w_)) a->dock_load();
    }
    static void dock_load_click(void* w_, void*, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        a->dock_load();
    }
    static void dock_open_session_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        if (dock_pressed(w_)) a->session_open_dialog((Widget_t*)w_);
    }
    static void dock_save_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        if (dock_pressed(w_)) a->session_save((Widget_t*)w_);
    }
    static void dock_save_as_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        if (dock_pressed(w_)) a->session_save_as_dialog((Widget_t*)w_);
    }
    static void dock_fit_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        if (dock_pressed(w_)) a->patchbay.fit_view();
    }
    static void dock_hide_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        if (dock_pressed(w_)) a->patchbay.set_dock(false);
    }
    static void dock_quit_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a || !dock_pressed(w_)) return;
        a->mh.shutdown_all();
        quit(a->top_window());
    }

    Widget_t* dock_button(Widget_t* parent, const char* label, int x, int y, int w, int h,
                          void (*cb)(void*, void*)) {
        Widget_t* b = add_button(parent, label, x, y, w, h);
        b->private_struct = this;
        b->func.expose_callback = draw_button;
        b->func.value_changed_callback = cb;
        return b;
    }
};
