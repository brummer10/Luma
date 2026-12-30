
/*
 * main.cpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2024 brummer <brummer@web.de>
 */

/****************************************************************
        main.cpp - lixputty interface for Luma LV2Host

        The standalone: command line, main window and the JACK
        client of the internal graph. Hosts, patchbay and sessions
        are in LumaApp.h, shared with the plugin.
****************************************************************/

#include "LumaApp.h"
#include "Systray.h"
#include "CmdParser.h"
#include "PwJack.h"
#include <thread>
#include <chrono>
#include <atomic>
#include <csignal>
#include <pthread.h>

LumaApp luma;

Widget_t* plugin_view = nullptr;
Widget_t* search_entry = nullptr;
Widget_t* preset_menu = nullptr;

evfunc lrelease;

char **list = nullptr;
int list_size = 0;

// Signals: SIGINT, SIGTERM, ... are blocked in every thread (see main()) and
// taken by this thread with sigwait(). A signal handler must not wait for the
// hosts or take the display lock, here we may.
static Xputty* g_app = nullptr;
static std::atomic<bool> g_sig_stop{false};
static std::thread g_sig_thread;

static void signal_thread(sigset_t set) {
    int sig = 0;
    if (sigwait(&set, &sig) != 0 || g_sig_stop.load()) return;   // SIGUSR1: leave
    // not under XLockDisplay: the hosts close their JACK clients
    // while we wait, and JACK clients may need the display
    luma.mh.shutdown_all();
    // the first window ends the main loop. Without any window (one plugin
    // from the command line) closing the plugin window did it already.
    Widget_t* top = luma.top_window();
    if (top) {
        XLockDisplay(top->app->dpy);
        quit(top);
        XFlush(top->app->dpy);
        XUnlockDisplay(top->app->dpy);
    } else if (g_app) {
        g_app->run = false;
    }
}

// convert plugin list to char** list for display
void fill_plugin_list() {
    listview_remove_list(plugin_view);
    for (int i = 0; i < list_size; ++i) {
        delete[] list[i];
    }
    delete[] list;
    list = nullptr;

    size_t n = luma.filtered_plugins.size();
    list_size = (int)n;
    list = new char*[n + 1];
    for (size_t i = 0; i < n; ++i) {
        list[i] = new char[luma.filtered_plugins[i].label.size() + 1];
        std::strcpy(list[i], luma.filtered_plugins[i].label.c_str());
    }
    list[n] = nullptr;
    listview_set_list(plugin_view, list, list_size);
    expose_widget(plugin_view);
}

static void filter_plugins(const std::string& search) {
    luma.filterPlugins(search);
    fill_plugin_list();
    widget_show_all(plugin_view);
}

// text input box callback
static void search_callback(void* w_, void*) {
    Widget_t *w = (Widget_t*)w_;
    const char* text = w->input_label;
    std::string txt = text ? text : "";
    if (!txt.empty()) txt.pop_back();
    filter_plugins(txt);
}

// the format was chosen: the list of that format, filtered by the text of the entry
static void format_callback(void* w_, void*) {
    Widget_t *w = (Widget_t*)w_;
    const PluginFormat f = LumaApp::format_from_index((int)adj_get_value(w->adj));
    if (f == luma.main_format) return;
    luma.main_format = f;
    search_callback(search_entry, nullptr);
}

// load a plugin
static bool loadPlugin() {
    int index = (int)adj_get_value(plugin_view->adj);
    if (index < 0 || index >= (int)luma.filtered_plugins.size()) {
        fprintf(stderr, "Failed to init plugin %i\n", index);
        return false;
    }
    std::string uri = luma.filtered_plugins[index].uri;
    bool v = luma.loadListed(luma.main_format, uri, luma.main_win->app);
    if (v) luma.set_exit_on_close(true);
    return v;
}

// load plugin button callback
static void load_plugin(void* w_, void* ) {
    Widget_t *w = (Widget_t*)w_;
    if (w->flags & HAS_POINTER && !adj_get_value(w->adj)){
        if (!loadPlugin()) {
            fprintf(stderr, "Failed to load plugin\n");
        }
    }
}

// load plugin double click callback
static void load_plugin(void*, void*, void* ) {
    if (!loadPlugin()) {
        fprintf(stderr, "Failed to load plugin\n");
    }
}

// open the JACK patchbay window
static void open_patchbay(void* w_, void*) {
    Widget_t *w = (Widget_t*)w_;
    if (w->flags & HAS_POINTER && !adj_get_value(w->adj)){
        luma.patchbay.show(w->app);
    }
}

// pop up a menu to select the Preset to load
static void check_presets(void *w_, void* button_, void* user_data) {
    Widget_t *w = (Widget_t*)w_;
    lrelease(w_, button_, user_data);
    XButtonEvent *xbutton = (XButtonEvent*)button_;
    if(xbutton->button == Button1) {
        if (luma.main_format != PluginFormat::LV2) return;    // presets: LV2 only
        int index = (int)adj_get_value(plugin_view->adj);
        if (index < 0 || index >= (int)luma.filtered_plugins.size()) return;
        std::string uri = luma.filtered_plugins[index].uri;
        luma.current_presets = luma.scanner.get_presets(uri.c_str());
        if (luma.current_presets.empty()) return;
        Widget_t *view_port = preset_menu->childlist->childs[0];
        int i = view_port->childlist->elem;
        for(;i>-1;i--) {
            menu_remove_item(preset_menu,view_port->childlist->childs[i]);
        }

        for (auto& p : luma.current_presets) {
            menu_add_item(preset_menu, p.label.c_str());
        }
        contex_menu_show(w, preset_menu, 12, xbutton);
    }
    
}

// load plugin and apply preset
static void load_preset(void* , void* item_, void* ) {
    if (!loadPlugin()) {
        fprintf(stderr, "fail to load plugin\n");
        return;
    }
    int index = *(int*)item_;
    if (index < 0 || index >= (int)luma.current_presets.size()) return;
    if (LV2Host* h = luma.cur_lv2()) h->applyPreset(luma.current_presets[index].uri, luma.current_presets[index].label);
}

// forward key press from window to text input box
void key_press(void *, void *key_, void *user_data) {
    search_entry->func.key_press_callback(search_entry, key_, user_data);
}

// quit button callback
static void quit_app(void* w_, void*) {
    Widget_t *w = (Widget_t*)w_;
    if (w->flags & HAS_POINTER && !adj_get_value(w->adj)){
        luma.mh.shutdown_all();
        quit(luma.main_win);
    }
}

static void session_open_button(void* w_, void*) {
    Widget_t *w = (Widget_t*)w_;
    if (w->flags & HAS_POINTER && !adj_get_value(w->adj)) luma.session_open_dialog(w);
}

static void session_save_button(void* w_, void*) {
    Widget_t *w = (Widget_t*)w_;
    if (w->flags & HAS_POINTER && !adj_get_value(w->adj)) luma.session_save(w);
}

// draw the window
static void draw_window(void *w_, void* ) {
    Widget_t *w = (Widget_t*)w_;
    if (!w) return;
    set_pattern(w,&w->color_scheme->selected,&w->color_scheme->normal,BACKGROUND_);
    cairo_paint (w->crb);
    set_pattern(w,&w->color_scheme->normal,&w->color_scheme->selected,BACKGROUND_);
    roundrec (w->crb,4,4,w->width-8,w->height-8, 8.0);
    cairo_set_line_width(w->crb,4);
    cairo_stroke(w->crb);
    cairo_new_path (w->crb);
}

void createWindow(Xputty *app) {
    TextEntry tx;

    Widget_t* win = create_window(app, DefaultRootWindow(app->dpy), 100, 100, 390, 540);
    luma.main_win = win;
    luma.register_top(win);
    widget_set_icon_from_png(win, LDVAR(Luma_png));
    set_widget_color(win, (Color_state)0, (Color_mod)1, 0.145f, 0.153f, 0.169f, 1.0f);
    set_widget_color(win, (Color_state)2, (Color_mod)1, 0.117f, 0.121f, 0.133f, 1.0f);
    win->func.expose_callback = draw_window;
    win->func.key_press_callback = key_press;
    widget_set_title(win, "Luma Host");

    search_entry = tx.addTextEntry(win, "", 20, 20, 262, 30);
    search_entry->func.value_changed_callback = search_callback;

    // the format of the plugins in the list
    Widget_t* format_box = add_combobox(win, "", 290, 20, 80, 30);
    combobox_add_entry(format_box, "LV2");
    combobox_add_entry(format_box, "CLAP");
    combobox_add_entry(format_box, "VST3");
    combobox_add_entry(format_box, "VST2");
    combobox_add_entry(format_box, "JSFX");
    combobox_add_entry(format_box, "LADSPA");
    combobox_set_active_entry(format_box, 0);
    format_box->func.expose_callback = draw_combobox;
    format_box->childlist->childs[0]->func.expose_callback = draw_combobox_button;
    format_box->func.value_changed_callback = format_callback;

    plugin_view = add_listview(win,"", 20, 70, 350, 350);
    set_widget_color(plugin_view->childlist->childs[0],
        (Color_state)0, (Color_mod)2, 0.102f, 0.106f, 0.118f, 1.0f);
    set_widget_color(plugin_view->childlist->childs[0],
        (Color_state)0, (Color_mod)3, 0.902f, 0.902f, 0.902f, 1.0f);
    set_widget_color(plugin_view->childlist->childs[0],
        (Color_state)0, (Color_mod)5, 0.188f, 0.196f, 0.220f, 1.0f);
    listview_set_scale_factor(plugin_view, 0.24);
    lrelease = plugin_view->func.button_release_callback;
    plugin_view->func.button_release_callback = check_presets;
    plugin_view->func.double_click_callback = load_plugin;
    listview_set_check_file(plugin_view, 0);
    //plugin_view->func.value_changed_callback = check_presets;

    Widget_t* list = plugin_view->childlist->childs[0];
    Widget_t* slider = plugin_view->childlist->childs[1];
    struct Row { Color_state st; float base[3]; float text; };
    const Row rows[] = {
        { NORMAL_,    {0.117f, 0.121f, 0.133f}, 0.90f },
        { PRELIGHT_,  {0.180f, 0.190f, 0.210f}, 1.00f },
        { SELECTED_,  {0.180f, 0.300f, 0.480f}, 1.00f },
        { ACTIVE_,    {0.220f, 0.350f, 0.550f}, 1.00f },
    };
    for (const Row& r : rows) {
        set_widget_color(list, r.st, BASE_, r.base[0], r.base[1], r.base[2], 1.0f);
        set_widget_color(list, r.st, TEXT_, r.text, r.text, r.text, 1.0f);
    }
    set_widget_color(list, NORMAL_,   FRAME_, 0.190f, 0.200f, 0.220f, 1.0f);
    set_widget_color(list, PRELIGHT_, FRAME_, 0.190f, 0.200f, 0.220f, 1.0f);
    set_widget_color(slider, NORMAL_,   BACKGROUND_, 0.200f, 0.210f, 0.220f, 1.0f);
    set_widget_color(slider, PRELIGHT_, BACKGROUND_, 0.180f, 0.190f, 0.210f, 1.0f);

    
    preset_menu = create_menu(plugin_view,25);
    preset_menu->func.button_release_callback = load_preset;

    Widget_t* open_session_btn = add_button(win,"Open Session", 20, 430, 170, 40);
    open_session_btn->func.expose_callback = draw_button;
    open_session_btn->func.value_changed_callback = session_open_button;

    Widget_t* save_session_btn = add_button(win,"Save Session", 200, 430, 170, 40);
    save_session_btn->func.expose_callback = draw_button;
    save_session_btn->func.value_changed_callback = session_save_button;

    Widget_t* load_btn = add_button(win,"Load Plugin", 20, 480, 120, 40);
    load_btn->func.expose_callback = draw_button;
    load_btn->func.value_changed_callback = load_plugin;

    Widget_t* patch_btn = add_button(win,"Patchbay", 148, 480, 94, 40);
    patch_btn->func.expose_callback = draw_button;
    patch_btn->func.value_changed_callback = open_patchbay;

    Widget_t* quit_btn = add_button(win, "Quit",250, 480, 120, 40);
    quit_btn->func.expose_callback = draw_button;
    quit_btn->func.value_changed_callback = quit_app;

    //all_plugins = temp.find_plugin_matches("");
    //filtered_plugins = all_plugins;
    fill_plugin_list();

    create_systray_widget(win, 0, 0, 240, 240);

    widget_show_all(win);
}

int main(int argc, char** argv)
{
    pwjack::maybe_restart(argc, argv);   // no JACK server, but PipeWire: use pw-jack

    auto t1 = std::chrono::high_resolution_clock::now();
    if (0 == XInitThreads())
        std::cerr << "Warning: XInitThreads() failed\n";
 
    // block the signals before any other thread exists, the threads inherit
    // the mask. SIGUSR1 only wakes the signal thread on a normal exit.
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGQUIT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGHUP);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    // the JACK server went away: end like for SIGTERM, the signal thread does it
    JackEngine::on_server_shutdown = []() { kill(getpid(), SIGTERM); };

    CmdParser cmd;

    if (!cmd.parseCmdLine(argc, argv)) {
        cmd.printUsage(argv[0]);
        return 1;
    }

    Xputty app;
    main_init(&app);

    std::shared_ptr<InternalGraph> graph;
    if (cmd.internal) {
        auto jack = std::make_unique<JackEngine>();
        JackEngine* jp = jack.get();            // owned by the graph from here on
        graph = std::make_shared<InternalGraph>();
        if (!graph->start(std::move(jack), "luma", 2, 2)) {
            std::cerr << "Fail to start the internal engine, is JACK running?\n";
            graph.reset();
            main_quit(&app);
            return 1;
        }
        jp->autoconnect_physical();
    }

    luma.attach(&app, graph);

    if (cmd.patchbay) {
        // The patchbay is the main window: plugins are loaded from its dock, closing
        // it ends the application. No anchor window needed, it is the first window.
        luma.patchbay.set_main_window(true);
        luma.patchbay.show(&app);
        if (!cmd.session.empty()) luma.session_load_from(cmd.session, luma.patchbay.widget());
        for (auto& p : cmd.opt) {
            std::string u = p.uri.value_or("");
            std::string pr = p.preset.value_or("");
            std::string uri_ = luma.loadPluginByNameOrUri(u, &app);
            if (!uri_.empty()) {
                if (!pr.empty()) luma.loadPresetByNameOrUri(uri_, pr);
            } else {
                std::cout << "Fail to load " << u << "\n";
            }
        }
    } else if (!cmd.opt.size()) {
        createWindow(&app);
        if (!cmd.session.empty()) luma.session_load_from(cmd.session, luma.main_win);
    } else {
        if (!cmd.uri) {
            luma.anchor = create_window(&app, DefaultRootWindow(app.dpy), 0, 0, 10, 10);
            luma.register_top(luma.anchor);
            // no main window here: the application ends when the last plugin is closed
            luma.mh.on_empty = []() {
                Widget_t* anchor = luma.anchor;
                if (!anchor || luma.session_busy.load()) return;
                XLockDisplay(anchor->app->dpy);
                quit(anchor);
                XFlush(anchor->app->dpy);
                XUnlockDisplay(anchor->app->dpy);
            };
        } else {
            // here the first window is the one of a plugin and libxputty ends the
            // application with it, so no reload of a plugin from its window
            luma.actions.request_layout = nullptr;
        }
        if (!cmd.session.empty()) luma.session_load_from(cmd.session, nullptr);
        bool ready = true;
        for (auto& p : cmd.opt) {
            std::string u = p.uri.value_or("");
            std::string pr = p.preset.value_or("");
            std::string uri_ = luma.loadPluginByNameOrUri(u, &app);
            if (!uri_.empty()) {
                if (!pr.empty()) {
                    luma.loadPresetByNameOrUri(uri_, pr);
                }
            } else {
                ready = false;
                std::cout << "Fail to load " << u << "\n";
            }
        }
        if (!ready) createWindow(&app);
    }
    auto t2 = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration<double>( t2 - t1 ).count();
    std::cout << duration << " sec for " << luma.all_plugins.size() << " Plugins" << std::endl;
    // signals which came in during the start are handled now
    g_app = &app;
    g_sig_thread = std::thread(signal_thread, sigs);
    main_run(&app);
    g_sig_stop.store(true);
    pthread_kill(g_sig_thread.native_handle(), SIGUSR1);
    g_sig_thread.join();
    for (int i = 0; i < list_size; ++i) {
        delete[] list[i];
    }
    delete[] list;
    luma.patchbay.shutdown();
    luma.mh.on_empty = nullptr;
    luma.mh.shutdown_all();
    if (graph) graph->stop();       // all plugins are closed here
    main_quit(&app);

    return 0;
}
