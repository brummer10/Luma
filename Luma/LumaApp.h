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

        The driver is not part of it: the standalone starts a JACK
        client for the internal graph, the plugin is driven by the
        host. The owner makes the graph and gives it to attach().
****************************************************************/

#include "MultiHost.hpp"
#include "ClapHost.hpp"
#include "Vst3Host.hpp"
#include "Vst2Host.hpp"
#include "LV2Host.hpp"
// after LV2Host: Xlib defines Bool, which lv2/atom/forge.h uses as a name
#include "JsfxHost.hpp"
#include "LadspaHost.hpp"
#ifndef ISPLUG
#include "JackEngine.hpp"
#endif
#include "InternalEngine.hpp"

#include "SessionManager.h"
#include "SilentUiBackend.hpp"
#ifndef NOGUI
#include "JsfxGfxViewXputty.hpp"
#include "XputtyUiBackend.cpp"
#include "StubGuiBackend.cpp"
#include "InternalUiBackend.cpp"
#include "XputtyHostWindow.hpp"
#include "XputtyParamWindow.hpp"
#include "XDefer.h"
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
    IPluginInstance* cur_host = nullptr;        // the plugin loaded last, any format
    LV2Host scanner;                            // plugin and preset scan

    // the plugin loaded last as LV2Host, null when it has another format. The things
    // that only LV2 has (presets) go through this.
    LV2Host* cur_lv2() {
        return (cur_host && cur_host->format() == PluginFormat::LV2) ? static_cast<LV2Host*>(cur_host) : nullptr;
    }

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
    // the CLAP plugins are scanned when a browser asks for them the first time
    std::vector<ClapPluginInfo> clap_info;
    std::vector<InfoPair> all_clap;
    bool clap_scanned = false;
    std::vector<Vst3PluginInfo> vst3_info;
    std::vector<InfoPair> all_vst3;
    bool vst3_scanned = false;
    std::vector<Vst2PluginInfo> vst2_info;
    std::vector<InfoPair> all_vst2;
    bool vst2_scanned = false;
    std::vector<JsfxPluginInfo> jsfx_info;
    std::vector<InfoPair> all_jsfx;
    bool jsfx_scanned = false;
    std::vector<LadspaPluginInfo> ladspa_info;
    std::vector<InfoPair> all_ladspa;
    bool ladspa_scanned = false;
    PluginFormat main_format = PluginFormat::LV2;   // the list of the main window
    std::vector<InfoPair> current_presets;
    std::string find_uri;

    LumaApp() = default;
    LumaApp(const LumaApp&) = delete;
    LumaApp& operator=(const LumaApp&) = delete;

    ~LumaApp() {
        for (int i = 0; i < dock_list_size; ++i) delete[] dock_list[i];
        delete[] dock_list;
    }

    // The application is ready to load plugins: scan them, set up the session.
    // g: the graph (null: one JACK client per plugin)
    void attach(Xputty* a, std::shared_ptr<InternalGraph> g) {
        app = a;
        graph = std::move(g);
        patchbay.actions = &actions;
        actions.owner_window = [this]() { return patchbay.toplevel_xid(); };
        session.actions = &actions;
        if (graph) patchbay.set_model(std::make_unique<InternalPatchbay>(graph));

        all_plugins = scanner.find_plugin_matches("");
        filtered_plugins = all_plugins;

        session.engine = graph ? "internal" : "jack";
        session.busy = [this](bool b) { session_busy.store(b); };
        session.load_plugin = [this](const SessionPlugin& p) -> std::string {
            PluginRef ref;
            ref.id = p.uri;
            ref.layout = p.layout;
            ref.path = p.path;
            if (p.format == "clap") ref.format = PluginFormat::CLAP;
            else if (p.format == "vst3") ref.format = PluginFormat::VST3;
            else if (p.format == "vst2") ref.format = PluginFormat::VST2;
            else if (p.format == "jsfx") ref.format = PluginFormat::JSFX;
            else if (p.format == "ladspa") ref.format = PluginFormat::LADSPA;
            else if (p.format != "lv2") return "";          // a format this Luma does not know
            if (!loadPlugin(ref, app, !p.gui || hide_plugin_guis, &p) || !cur_host) return "";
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
        patchbay.on_layout = [this](const std::string& name, const std::string& layout) {
            std::string err;
            if (!session.change_layout(name, layout, err)) fprintf(stderr, "luma: %s\n", err.c_str());
        };
#ifndef NOGUI
        // from the header of a plugin window, which the reload destroys
        actions.request_layout = [this](const std::string& name, const std::string& layout) {
            x_defer(app, [this, name, layout]() {
                if (patchbay.on_layout) patchbay.on_layout(name, layout);
            });
        };
#endif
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

    // The application a widget belongs to. The widget that gets passed to a
    // dialog (a button of the dock, a top level window) carries it in its
    // private_struct, see register_top().
    static LumaApp* of(void* w_) {
        return w_ ? (LumaApp*)((Widget_t*)w_)->private_struct : nullptr;
    }

    // a top level window of this application (main window, patchbay)
    void register_top(Widget_t* w) {
        w->private_struct = this;
    }

    /************************************************************
        loading plugins
    ************************************************************/

    // filter plugins by name or uri
    void filterPlugins(const std::string& search) {
        filter_into(filtered_plugins, search, main_format);
    }

    void ensure_clap() {
        if (clap_scanned) return;
        // one entry for an id: the same plugin in two places is listed once, the first one counts
        clap_info.clear();
        all_clap.clear();
        for (auto& c : ClapScanner().scan()) {
            bool known = false;
            for (auto& k : clap_info) known = known || k.id == c.id;
            if (known) continue;
            clap_info.push_back(c);
            all_clap.push_back({c.id, c.name});
        }
        clap_scanned = true;
    }

    void ensure_vst3() {
        if (vst3_scanned) return;
        // one entry for an id, like the CLAP plugins
        vst3_info.clear();
        all_vst3.clear();
        for (auto& c : Vst3Scanner().scan()) {
            bool known = false;
            for (auto& k : vst3_info) known = known || k.id == c.id;
            if (known) continue;
            vst3_info.push_back(c);
            all_vst3.push_back({c.id, c.name});
        }
        vst3_scanned = true;
    }

    void ensure_vst2() {
        if (vst2_scanned) return;
        vst2_info.clear();
        all_vst2.clear();
        for (auto& c : Vst2Scanner().scan()) {
            bool known = false;
            for (auto& k : vst2_info) known = known || k.id == c.id;
            if (known) continue;
            vst2_info.push_back(c);
            all_vst2.push_back({c.id, c.name});
        }
        vst2_scanned = true;
    }

    void ensure_jsfx() {
        if (jsfx_scanned) return;
        jsfx_info.clear();
        all_jsfx.clear();
        for (auto& c : JsfxScanner().scan()) {
            bool known = false;
            for (auto& k : jsfx_info) known = known || k.id == c.id;
            if (known) continue;
            jsfx_info.push_back(c);
            all_jsfx.push_back({c.id, c.name});
        }
        jsfx_scanned = true;
    }

    void ensure_ladspa() {
        if (ladspa_scanned) return;
        ladspa_info.clear();
        all_ladspa.clear();
        for (auto& c : LadspaScanner().scan()) {
            ladspa_info.push_back(c);
            all_ladspa.push_back({c.id, c.name});
        }
        ladspa_scanned = true;
    }

    // the format of an entry of the ComboBox of a browser
    static PluginFormat format_from_index(int i) {
        return i == 1 ? PluginFormat::CLAP : i == 2 ? PluginFormat::VST3
             : i == 3 ? PluginFormat::VST2 : i == 4 ? PluginFormat::JSFX : i == 5 ? PluginFormat::LADSPA : PluginFormat::LV2;
    }

    // the plugins a browser lists for a format
    const std::vector<InfoPair>& plugin_list(PluginFormat f) {
        if (f == PluginFormat::CLAP) {
            ensure_clap();
            return all_clap;
        }
        if (f == PluginFormat::VST3) {
            ensure_vst3();
            return all_vst3;
        }
        if (f == PluginFormat::VST2) {
            ensure_vst2();
            return all_vst2;
        }
        if (f == PluginFormat::JSFX) {
            ensure_jsfx();
            return all_jsfx;
        }
        if (f == PluginFormat::LADSPA) {
            ensure_ladspa();
            return all_ladspa;
        }
        return all_plugins;
    }

    // what to load for an entry of such a list
    PluginRef plugin_ref(PluginFormat f, const std::string& id) {
        PluginRef r;
        r.format = f;
        r.id = id;
        if (f == PluginFormat::CLAP) {
            ensure_clap();
            for (auto& c : clap_info)
                if (c.id == id) { r.path = c.path; break; }
        } else if (f == PluginFormat::VST3) {
            ensure_vst3();
            for (auto& c : vst3_info)
                if (c.id == id) { r.path = c.path; break; }
        } else if (f == PluginFormat::VST2) {
            ensure_vst2();
            for (auto& c : vst2_info)
                if (c.id == id) { r.path = c.path; break; }
        } else if (f == PluginFormat::JSFX) {
            ensure_jsfx();
            for (auto& c : jsfx_info)
                if (c.id == id) { r.path = c.path; break; }
        } else if (f == PluginFormat::LADSPA) {
            ensure_ladspa();
            for (auto& c : ladspa_info)
                if (c.id == id) { r.path = c.path; break; }
        }
        return r;
    }

#ifndef NOGUI
    // the editor for plugins without GUI
    static ParamWindowFactory param_window(Xputty* xapp) {
        return [xapp](ParamModel m) -> std::unique_ptr<IHostWindow> {
            return std::make_unique<XputtyParamWindow>(xapp, std::move(m));
        };
    }
#endif

    bool loadListed(PluginFormat f, const std::string& id, Xputty *xapp) {
        return loadPlugin(plugin_ref(f, id), xapp);
    }

    void set_exit_on_close(bool v) {
        cur_host->set_exit_on_close(v);
    }

    bool loadPluginByUri(std::string uri, Xputty *xapp, bool start_hidden = false,
                         const SessionPlugin* saved = nullptr) {
        PluginRef ref;
        ref.id = uri;
        return loadPlugin(ref, xapp, start_hidden, saved);
    }

    bool loadPlugin(const PluginRef& ref, Xputty *xapp, bool start_hidden = false,
                    const SessionPlugin* saved = nullptr) {
        cur_host = nullptr;
        LV2Host* lv2 = nullptr;
        switch (ref.format) {
            case PluginFormat::LV2:
                lv2 = mh.create_instance<LV2Host>();
                cur_host = lv2;
                break;
            case PluginFormat::VST3: {
                Vst3Host* v3 = mh.create_instance<Vst3Host>();
                cur_host = v3;
                // the GUI of the plugin goes into a window of this application
                #ifndef NOGUI
                if (gui) {
                    v3->set_window_factory([xapp]() { return std::make_unique<XputtyHostWindow>(xapp); });
                    v3->set_param_window_factory(param_window(xapp));
                }
                #endif
                break;
            }
            case PluginFormat::VST2: {
                Vst2Host* v2 = mh.create_instance<Vst2Host>();
                cur_host = v2;
                v2->set_main_thread_runner([this](std::function<bool()> f) { return mh.invoke(std::move(f)); });
                #ifndef NOGUI
                if (gui) {
                    v2->set_window_factory([xapp]() { return std::make_unique<XputtyHostWindow>(xapp); });
                    v2->set_param_window_factory(param_window(xapp));
                }
                #endif
                break;
            }
            case PluginFormat::JSFX: {
                JsfxHost* js = mh.create_instance<JsfxHost>();
                cur_host = js;
                js->set_main_thread_runner([this](std::function<bool()> f) { return mh.invoke(std::move(f)); });
                #ifndef NOGUI
                if (gui) {
                    // LUMA_JSFX_VIEW=x11 takes the plain X11 view
                    const char* v = std::getenv("LUMA_JSFX_VIEW");
                    if (!v || std::string(v) != "x11")
                        js->set_view_factory([xapp]() { return std::make_unique<JsfxGfxViewXputty>(xapp); });
                    js->set_window_factory([xapp]() { return std::make_unique<XputtyHostWindow>(xapp); });
                    js->set_param_window_factory(param_window(xapp));
                }
                #endif
                break;
            }
            case PluginFormat::LADSPA: {
                LadspaHost* ls = mh.create_instance<LadspaHost>();
                cur_host = ls;
                ls->set_main_thread_runner([this](std::function<bool()> f) { return mh.invoke(std::move(f)); });
                #ifndef NOGUI
                if (gui) ls->set_param_window_factory(param_window(xapp));
                #endif
                break;
            }
            case PluginFormat::CLAP: {
                ClapHost* clap = mh.create_instance<ClapHost>();
                cur_host = clap;
                clap->set_main_thread_runner([this](std::function<bool()> f) { return mh.invoke(std::move(f)); });
                // the GUI of the plugin goes into a window of this application
                #ifndef NOGUI
                if (gui) {
                    clap->set_window_factory([xapp]() { return std::make_unique<XputtyHostWindow>(xapp); });
                    clap->set_param_window_factory(param_window(xapp));
                }
                #endif
                break;
            }
            default:
                fprintf(stderr, "Failed to init plugin: this plugin format is not supported yet\n");
                return false;
        }
        cur_host->setHostActions(&actions);
        if (graph) cur_host->set_engine(std::make_unique<InternalEngine>(graph));
        #ifndef ISPLUG
        else cur_host->set_engine(std::make_unique<JackEngine>());
        #endif
        if (lv2) lv2->set_resource(xapp);
        cur_host->setStartHidden(start_hidden);
        if (saved && saved->has_window)
            cur_host->setStartGeometry(saved->win_x, saved->win_y, saved->win_w, saved->win_h);
        // the UI backends are the business of LV2, other formats bring their own GUI
        if (lv2) {
            // no display, in a plugin: no console that reads the stdin of the host
            if (!gui && !standalone) lv2->replaceNoGuiBackend(std::make_shared<SilentUiBackend>());
            #ifndef NOGUI
            if (gui) {
            lv2->replaceNoGuiBackend(std::make_shared<InternalUiBackend>());
            lv2->register_ui_backend(std::make_shared<XputtyUiBackend>());
            lv2->set_param_window_factory(param_window(xapp));
            //lv2->register_ui_backend(std::make_shared<StubGuiBackend>());
            #if defined(HAVE_GTK2)
            lv2->register_ui_backend(std::make_shared<Gtk2UiBackend>());
            #endif
            }
            #endif
        }
        IPluginInstance* h = cur_host;
        auto start = [h, &ref]() {
            if (!h->load(ref)) return false;
            if (h->initUi()) h->setRun();
            return true;
        };
        // CLAP, VST3, VST2, JSFX and LADSPA: load and GUI in the thread which later runs the plugin.
        // JUCE takes that one as its message thread, a load from another one hangs.
        const bool own_thread = ref.format != PluginFormat::LV2;
        const bool ok = own_thread ? mh.invoke(start) : start();
        if (!ok) fprintf(stderr, "Failed to init plugin\n");
        return ok;
    }

    std::string& loadPluginByNameOrUri(std::string name, Xputty *xapp) {
        filterPlugins(name);
        find_uri.clear();
        if (filtered_plugins.size() == 1) {
            find_uri = filtered_plugins[0].uri;
            loadPluginByUri(find_uri, xapp);
        } else if (filtered_plugins.empty()) {
            // no LV2 plugin of that name: a CLAP plugin by its id or its name
            std::string needle = name;
            std::transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
            std::vector<ClapPluginInfo> found;
            ensure_clap();
            for (auto& c : clap_info) {
                std::string n = c.name;
                std::transform(n.begin(), n.end(), n.begin(), ::tolower);
                if (c.id == name || n.find(needle) != std::string::npos) found.push_back(c);
            }
            if (found.size() == 1) {
                PluginRef ref;
                ref.format = PluginFormat::CLAP;
                ref.id = found[0].id;
                ref.path = found[0].path;
                find_uri = ref.id;
                loadPlugin(ref, xapp);
            } else if (found.empty()) {
                // and then a VST3 plugin
                std::vector<Vst3PluginInfo> v3;
                ensure_vst3();
                for (auto& c : vst3_info) {
                    std::string n = c.name;
                    std::transform(n.begin(), n.end(), n.begin(), ::tolower);
                    if (c.id == name || n.find(needle) != std::string::npos) v3.push_back(c);
                }
                if (v3.empty()) {
                    // and last a VST2 plugin
                    std::vector<Vst2PluginInfo> v2;
                    ensure_vst2();
                    for (auto& c : vst2_info) {
                        std::string n = c.name;
                        std::transform(n.begin(), n.end(), n.begin(), ::tolower);
                        if (c.id == name || n.find(needle) != std::string::npos) v2.push_back(c);
                    }
                    if (v2.size() == 1) {
                        PluginRef ref;
                        ref.format = PluginFormat::VST2;
                        ref.id = v2[0].id;
                        ref.path = v2[0].path;
                        find_uri = ref.id;
                        loadPlugin(ref, xapp);
                    } else if (v2.empty()) {
                        // and then a JSFX effect
                        std::vector<JsfxPluginInfo> js;
                        ensure_jsfx();
                        for (auto& c : jsfx_info) {
                            std::string n = c.name;
                            std::transform(n.begin(), n.end(), n.begin(), ::tolower);
                            if (c.id == name || n.find(needle) != std::string::npos) js.push_back(c);
                        }
                        if (js.size() == 1) {
                            PluginRef ref;
                            ref.format = PluginFormat::JSFX;
                            ref.id = js[0].id;
                            ref.path = js[0].path;
                            find_uri = ref.id;
                            loadPlugin(ref, xapp);
                        } else if (js.empty()) {
                            // and last a LADSPA plugin, by id, label or name
                            std::vector<LadspaPluginInfo> ls;
                            ensure_ladspa();
                            for (auto& c : ladspa_info) {
                                std::string n = c.name;
                                std::transform(n.begin(), n.end(), n.begin(), ::tolower);
                                if (c.id == name || c.id.substr(c.id.find(".so:") + 4) == name) {
                                    ls = {c};
                                    break;
                                }
                                if (n.find(needle) != std::string::npos) ls.push_back(c);
                            }
                            if (ls.size() == 1) {
                                PluginRef ref;
                                ref.format = PluginFormat::LADSPA;
                                ref.id = ls[0].id;
                                ref.path = ls[0].path;
                                find_uri = ref.id;
                                loadPlugin(ref, xapp);
                            }
                        }
                    }
                } else if (v3.size() == 1) {
                    PluginRef ref;
                    ref.format = PluginFormat::VST3;
                    ref.id = v3[0].id;
                    ref.path = v3[0].path;
                    find_uri = ref.id;
                    loadPlugin(ref, xapp);
                }
            }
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
                if (LV2Host* h = cur_lv2()) h->applyPreset(p.uri, p.label);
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

        dock_entry = tx.addTextEntry(parent, "", 10, dy + 8, 214, 26);
        dock_entry->private_struct = this;
        set_widget_color(dock_entry, NORMAL_, BASE_, 0.075f, 0.080f, 0.090f, 1.0f);
        dock_entry_key = dock_entry->func.key_press_callback;
        dock_entry->func.key_press_callback = dock_entry_key_callback;
        dock_entry->func.value_changed_callback = dock_search_callback;
        dock_entry->func.button_press_callback = dock_entry_press_callback;

        // A DAW may send the keys to our window instead of the one under the
        // pointer, so the window passes them on after a click into the search box.
        dock_typing = false;
        window_key = parent->func.key_press_callback;
        parent->func.key_press_callback = window_key_callback;
        window_press = parent->func.button_press_callback;
        parent->func.button_press_callback = window_press_callback;

        // the format of the plugins in the list
        dock_format_box = add_combobox(parent, "", 230, dy + 8, 80, 26);
        dock_format_box->private_struct = this;
        combobox_add_entry(dock_format_box, "LV2");
        combobox_add_entry(dock_format_box, "CLAP");
        combobox_add_entry(dock_format_box, "VST3");
        combobox_add_entry(dock_format_box, "VST2");
        combobox_add_entry(dock_format_box, "JSFX");
        combobox_add_entry(dock_format_box, "LADSPA");
        combobox_set_menu_size(dock_format_box, 6);
        combobox_set_active_entry(dock_format_box, 0);
        dock_format_box->func.expose_callback = draw_combobox;
        dock_format_box->childlist->childs[0]->func.expose_callback = draw_combobox_button;
        dock_format_box->func.value_changed_callback = dock_format_callback;

        dock_view = add_listview(parent, "", 10, dy + 40, 300, 145);
        dock_view->private_struct = this;
        // every row is drawn in the state colors: base = row, frame = the line between rows
        {
            Widget_t* list = dock_view->childlist->childs[0];
            Widget_t* slider = dock_view->childlist->childs[1];
            struct Row { Color_state st; float base[3]; float text; };
            const Row rows[] = {
                { NORMAL_,    {0.117f, 0.121f, 0.133f}, 0.90f },  // like the canvas
                { PRELIGHT_,  {0.180f, 0.190f, 0.210f}, 1.00f },  // like a hovered button
                { SELECTED_,  {0.180f, 0.300f, 0.480f}, 1.00f },
                { ACTIVE_,    {0.220f, 0.350f, 0.550f}, 1.00f },  // selected and hovered
            };
            for (const Row& r : rows) {
                set_widget_color(list, r.st, BASE_, r.base[0], r.base[1], r.base[2], 1.0f);
                set_widget_color(list, r.st, TEXT_, r.text, r.text, r.text, 1.0f);
            }
            set_widget_color(list, NORMAL_,   FRAME_, 0.190f, 0.200f, 0.220f, 1.0f);
            set_widget_color(list, PRELIGHT_, FRAME_, 0.190f, 0.200f, 0.220f, 1.0f);
            set_widget_color(slider, NORMAL_,   BACKGROUND_, 0.200f, 0.210f, 0.220f, 1.0f);
            set_widget_color(slider, PRELIGHT_, BACKGROUND_, 0.180f, 0.190f, 0.210f, 1.0f);
        }

        listview_set_scale_factor(dock_view, 0.24);
        listview_set_check_file(dock_view, 0);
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

        // info about the plugin selected in the list, right of the buttons
        constexpr int info_x = 610;
        dock_info = create_widget(parent->app, parent, info_x, dy + 8, PatchbayWindow::START_W - info_x - 10, 177);
        dock_info->private_struct = this;
        dock_info->func.expose_callback = draw_dock_info;

        dock_filtered = all_plugins;
        dock_fill_list();
    }

private:
    Widget_t* dock_view = nullptr;
    Widget_t* dock_entry = nullptr;
    Widget_t* dock_menu = nullptr;
    Widget_t* dock_info = nullptr;   // class, ports, UI and author of the selected plugin
    PluginInfo dock_info_data;
    // what the descriptor of a CLAP or VST3 plugin says (they have no ports to show)
    struct { std::string klass, version, vendor, id; } dock_desc;
    bool dock_info_is_desc = false;
    PluginFormat dock_format = PluginFormat::LV2;
    Widget_t* dock_format_box = nullptr;     // the format of the list: LV2, CLAP
    std::vector<InfoPair> dock_filtered;
    std::vector<InfoPair> dock_presets;
    char** dock_list = nullptr;
    int dock_list_size = 0;
    evfunc dock_lrelease = nullptr;
    evfunc dock_entry_key = nullptr;
    evfunc window_key = nullptr;            // the shortcuts of the patchbay window
    evfunc window_press = nullptr;
    bool dock_typing = false;               // the search box was clicked last
    std::string dialog_start;

    void filter_into(std::vector<InfoPair>& out, const std::string& search,
                     PluginFormat format = PluginFormat::LV2) {
        out.clear();
        std::string needle = search;
        std::transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
        for (auto& p : plugin_list(format)) {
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
        dock_update_info();
    }

    // read the info of the selected plugin and redraw the info field
    void dock_update_info() {
        dock_info_data = PluginInfo();
        dock_info_is_desc = (dock_format != PluginFormat::LV2);
        int index = (int)adj_get_value(dock_view->adj);
        if (index >= 0 && index < (int)dock_filtered.size()) {
            if (dock_info_is_desc) {
                // the ports exist only in an instance, the descriptor tells the rest
                dock_info_data.valid = false;
                const std::string& id = dock_filtered[index].uri;
                if (dock_format == PluginFormat::CLAP) {
                    for (auto& c : clap_info)
                        if (c.id == id) {
                            std::string feats;
                            for (const auto& f : c.features) feats += (feats.empty() ? "" : ", ") + f;
                            dock_desc = { feats, c.version, c.vendor, c.id };
                            dock_info_data.valid = true;
                            break;
                        }
                } else if (dock_format == PluginFormat::JSFX) {
                    for (auto& c : jsfx_info)
                        if (c.id == id) {
                            dock_desc = { c.tags, "", c.author, c.id };
                            dock_info_data.valid = true;
                            break;
                        }
                } else if (dock_format == PluginFormat::LADSPA) {
                    for (auto& c : ladspa_info)
                        if (c.id == id) {
                            dock_desc = { "ID " + std::to_string(c.unique_id), "", c.maker, c.id };
                            dock_info_data.valid = true;
                            break;
                        }
                } else if (dock_format == PluginFormat::VST2) {
                    for (auto& c : vst2_info)
                        if (c.id == id) {
                            dock_desc = { c.synth ? "Instrument" : "Effect", "", c.vendor, c.id };
                            dock_info_data.valid = true;
                            break;
                        }
                } else {
                    for (auto& c : vst3_info)
                        if (c.id == id) {
                            dock_desc = { c.categories, c.version, c.vendor, c.id };
                            dock_info_data.valid = true;
                            break;
                        }
                }
            } else {
                dock_info_data = scanner.get_plugin_info(dock_filtered[index].uri.c_str());
            }
        }
        if (dock_info) expose_widget(dock_info);
    }

    static void draw_dock_info(void *w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        if (!w) return;
        LumaApp* a = (LumaApp*)w->private_struct;
        Metrics_t metrics;
        os_get_window_metrics(w, &metrics);
        if (!metrics.visible) return;
        const int width = metrics.width, height = metrics.height;
        cairo_t* cr = w->crb;

        // the dock behind, then a well like the list next to it
        cairo_set_source_rgb(cr, 0.145, 0.153, 0.169);
        cairo_paint(cr);
        cairo_new_path(cr);   // roundrec only adds arcs to the current path
        roundrec(cr, 1.5, 1.5, width - 3, height - 3, 6.0);
        cairo_set_source_rgb(cr, 0.117, 0.121, 0.133);
        cairo_fill_preserve(cr);
        cairo_set_source_rgb(cr, 0.190, 0.200, 0.220);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
        if (!a || !a->dock_info_data.valid) return;
        const PluginInfo& i = a->dock_info_data;

        auto ports = [&]() {
            std::string r = std::to_string(i.audio_in) + " in / " + std::to_string(i.audio_out) + " out";
            return r;
        };
        auto midi = [&]() {
            if (i.midi_in && i.midi_out) return std::string("in / out");
            if (i.midi_in) return std::string("in");
            if (i.midi_out) return std::string("out");
            return std::string("-");
        };
        struct Row { const char* key; std::string val; };
        std::vector<Row> rows;
        if (a->dock_info_is_desc) {
            // the descriptor of a CLAP, VST3, VST2, JSFX or LADSPA plugin: class, version, vendor and id
            const auto& c = a->dock_desc;
            rows = {
                { "Class",   c.klass.empty() ? "-" : c.klass },
                { "Version", c.version.empty() ? "-" : c.version },
                { "Author",  c.vendor.empty() ? "-" : c.vendor },
                { "Id",      c.id },
            };
        } else {
            rows = {
                { "Class",  i.klass.empty()  ? "-" : i.klass  },
                { "Audio",  ports()  },
                { "MIDI",   midi()   },
                { "UI",     i.ui },
                { "Author", i.author.empty() ? "-" : i.author },
            };
        }

        cairo_set_font_size(cr, (w->app->normal_font + 1) / w->scale.ascale);
        const double key_w = 62, pad = 12, row_h = 28;
        double y = 28;
        for (const auto& r : rows) {
            cairo_set_source_rgb(cr, 0.560, 0.600, 0.650);
            cairo_move_to(cr, pad, y);
            cairo_text_path (cr, r.key);
            cairo_fill (cr);
            // cut a long value, so it stays inside the field
            std::string v = r.val;
            cairo_text_extents_t e;
            cairo_text_extents(cr, v.c_str(), &e);
            const double room = width - pad - key_w - pad;
            while (e.x_advance > room && v.size() > 1) {
                v.pop_back();
                while (v.size() > 1 && ((unsigned char)v.back() & 0xC0) == 0x80) v.pop_back();  // keep utf-8 whole
                cairo_text_extents(cr, (v + "...").c_str(), &e);
            }
            if (v != r.val) v += "...";
            cairo_set_source_rgb(cr, 0.900, 0.900, 0.900);
            cairo_move_to(cr, pad + key_w, y);
            cairo_text_path (cr, v.c_str());
            cairo_fill (cr);
            y += row_h;
        }
    }

    void dock_filter(const std::string& search) {
        filter_into(dock_filtered, search, dock_format);
        dock_fill_list();
        widget_show_all(dock_view);
    }

    bool dock_load() {
        int index = dock_view ? (int)adj_get_value(dock_view->adj) : -1;
        if (index < 0 || index >= (int)dock_filtered.size()) {
            fprintf(stderr, "No plugin selected\n");
            return false;
        }
        if (!app || !loadListed(dock_format, dock_filtered[index].uri, app)) {
            fprintf(stderr, "Failed to load plugin\n");
            return false;
        }
        return true;
    }

    // the format was chosen: the list of that format, filtered by the text of the entry
    static void dock_format_callback(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        const PluginFormat f = format_from_index((int)adj_get_value(w->adj));
        if (f == a->dock_format) return;
        a->dock_format = f;
        a->dock_presets.clear();
        std::string txt = a->dock_entry ? a->dock_entry->input_label : "";
        if (!txt.empty()) txt.pop_back(); // the cursor
        a->dock_filter(txt);
    }

    static void dock_search_callback(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        std::string txt = w->input_label;
        if (!txt.empty()) txt.pop_back(); // the cursor
        a->dock_filter(txt);
    }

    static void dock_entry_press_callback(void* w_, void*, void*) {
        LumaApp* a = of(w_);
        if (a) a->dock_typing = true;
    }

    // a click on the background ends the typing
    static void window_press_callback(void* w_, void* button_, void* user_data) {
        LumaApp* a = of(w_);
        if (!a) return;
        a->dock_typing = false;
        if (a->window_press) a->window_press(w_, button_, user_data);
    }

    // keys which arrive at the window: to the search box, or to the shortcuts
    static void window_key_callback(void* w_, void* key_, void* user_data) {
        LumaApp* a = of(w_);
        if (!a) return;
        if (a->dock_typing && a->dock_entry) {
            if (XLookupKeysym((XKeyEvent*)key_, 0) != XK_Escape) {
                dock_entry_key_callback(a->dock_entry, key_, user_data);
                return;
            }
            a->dock_typing = false;
            return;
        }
        if (a->window_key) a->window_key(w_, key_, user_data);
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
        a->dock_update_info();
        int index = (int)adj_get_value(a->dock_view->adj);
        if (index < 0 || index >= (int)a->dock_filtered.size()) return;
        if (a->dock_format != PluginFormat::LV2) return;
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
        a->dock_typing = false;
        int index = *(int*)item_;
        if (index < 0 || index >= (int)a->dock_presets.size()) return;
        if (LV2Host* h = a->cur_lv2()) h->applyPreset(a->dock_presets[index].uri, a->dock_presets[index].label);
    }

    static bool dock_pressed(void* w_) {
        Widget_t *w = (Widget_t*)w_;
        return (w->flags & HAS_POINTER) && !adj_get_value(w->adj);
    }
    static void dock_load_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        a->dock_typing = false;
        if (dock_pressed(w_)) a->dock_load();
    }
    static void dock_load_click(void* w_, void*, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        a->dock_typing = false;
        a->dock_load();
    }
    static void dock_open_session_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        a->dock_typing = false;
        if (dock_pressed(w_)) a->session_open_dialog((Widget_t*)w_);
    }
    static void dock_save_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        a->dock_typing = false;
        if (dock_pressed(w_)) a->session_save((Widget_t*)w_);
    }
    static void dock_save_as_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        a->dock_typing = false;
        if (dock_pressed(w_)) a->session_save_as_dialog((Widget_t*)w_);
    }
    static void dock_fit_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        a->dock_typing = false;
        if (dock_pressed(w_)) a->patchbay.fit_view();
    }
    static void dock_hide_button(void* w_, void*) {
        Widget_t *w = (Widget_t*)w_;
        LumaApp* a = (LumaApp*)w->private_struct;
        if (!a) return;
        a->dock_typing = false;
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
