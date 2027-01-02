
/*
 * Vst3Host.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "travesty/factory.h"
#include "travesty/component.h"
#include "travesty/audio_processor.h"
#include "travesty/edit_controller.h"
#include "travesty/events.h"
#include "travesty/host.h"
#include "travesty/message.h"
#include "travesty/view.h"

#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Vst3ConnectionProxy.hpp"
#include "IDspEngine.hpp"
#include "IPluginInstance.hpp"
#include "HostActions.hpp"
#include "DummyEngine.hpp"
#include "Vst3Scanner.hpp"
#include "IHostWindow.hpp"
#include "ParamModel.hpp"

/****************************************************************
    Vst3Host.hpp - host one VST3 plugin, the VST3 counterpart of ClapHost.

    The plugin is a component (the processor) and an edit controller, in one
    object or in two. The engine (IDspEngine) gives the ports and calls
    process(). The parameters are the controls of HostActions: the id of a VST3
    parameter is the "port", the value is the normalized one (0..1). The GUI
    (IPlugView, "X11EmbedWindowID") is embedded into the window of an
    IHostWindow; the host gives the run loop (timers and file descriptors)
    that VST3 GUIs on Linux ask the IPlugFrame for.

    The interfaces VST3 wants from the host are COM objects in the plain C
    form of "travesty": a struct that starts with the function table, handed
    out as a pointer to a pointer to it (the "box").

    Threads:  the audio thread runs process(), everything else is the main
              thread of VST3 (load, parameters of the controller, state,
              the GUI, runUi(), closeHost()). What other threads ask for (show,
              hide, a new size) is only noted and done in runUi().
****************************************************************/

class Vst3Host : public IPluginInstance {
public:
    Vst3Host() {
        engine = std::make_unique<DummyEngine>();
        host_app.init(this);
        frame.init(this);
        run_loop.init(this);
        handler.init(this);
        handler2.init(this);
        in_events.init();
        out_events.init();
        in_params.init();
        out_params.init();
        std::memset(&proc_ctx, 0, sizeof(proc_ctx));
    }

    ~Vst3Host() { closeHost(); }

    Vst3Host(const Vst3Host&) = delete;
    Vst3Host& operator=(const Vst3Host&) = delete;

/****************************************************************
                    IPluginInstance
****************************************************************/

    PluginFormat format() const override { return PluginFormat::VST3; }

    void set_engine(std::unique_ptr<IDspEngine> e) override { engine = std::move(e); }
    void setHostActions(HostActions* a) override { actions_ = a ? a : &HostActions::global(); }

    // the window of the GUI comes from the owner of the host (the toolkit), set before initUi()
    void set_window_factory(std::function<std::unique_ptr<IHostWindow>()> f) {
        window_factory = std::move(f);
    }

    // the editor for a plugin without (usable) GUI, set before initUi()
    void set_param_window_factory(ParamWindowFactory f) { param_window_factory = std::move(f); }

    void setStartHidden(bool hidden) override { start_hidden = hidden; }
    void setStartGeometry(int x, int y, int w, int h) override {
        start_geo.x = x; start_geo.y = y; start_geo.w = w; start_geo.h = h;
        has_start_geo = true;
    }
    void set_exit_on_close(bool v) override { exit_on_close = v; }
    bool is_nogui() override { return !has_gui.load(); }

    bool load(const PluginRef& ref) override {
        if (ref.format != PluginFormat::VST3 || ref.id.empty()) return false;
        if (!Vst3Scanner::from_hex(ref.id, class_id)) return false;
        plugin_id = ref.id;
        wanted_layout = ref.layout;
        const bool ok = open_module(ref) && create_plugin() && init_engine() && init_layout() && init_buses()
                        && init_params() && init_ports() && activate_plugin();
        if (!ok) closeHost();
        else init_midi_learn();
        return ok;
    }

    bool initUi() override {
        init_gui();                 // a plugin without a (usable) GUI runs without it
        init_param_window();        // or with our editor
        register_host_actions();
        return engine->activate();
    }

    void setRun() override { run.store(true, std::memory_order_release); }
    bool getRun() override { return run.load(); }
    bool isDown() override { return is_down.load(); }

    std::string getInstanceName() const override {
        return engine ? engine->instance_name() : std::string();
    }

    // called ~60 times a second by the UI thread of MultiHost
    void runUi() override {
        if (!run.load()) return;
        if (shutdown_requested.load()) {
            shutdown.store(true, std::memory_order_release);
            run.store(false, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            closeHost();
            return;
        }
        if (!component) return;
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        proxy.deliver();                      // messages of the component
        midi_learn.poll([this](uint32_t port, float v) { set_control(port, v); });
        if (latency_changed.exchange(false)) update_latency();
        if (values_changed.exchange(false)) refresh_values();
        push_params_to_controller();
        service_gui();
        service_timers();
        service_fds();
    }

    void request_shutdown() override {
        shutdown_requested.store(true, std::memory_order_release);
    }

    void closeHost() override {
        if (closed.exchange(true)) return;
        shutdown.store(true, std::memory_order_release);
        unregister_host_actions();
        engine->deactivate();                 // no process() runs after this
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        close_gui();                          // the view goes before the controller
        if (processor && processing) {
            v3_cpp_obj(processor)->set_processing(processor, false);
            processing = false;
        }
        if (component && active) {
            v3_cpp_obj(component)->set_active(component, false);
            active = false;
        }
        if (comp_point && ctrl_point) {
            v3_cpp_obj(comp_point)->disconnect(comp_point, proxy.iface());
            v3_cpp_obj(ctrl_point)->disconnect(ctrl_point, comp_point);
        }
        if (controller) v3_cpp_obj(controller)->set_component_handler(controller, nullptr);
        proxy.close();                        // messages still waiting, before their owner goes
        if (comp_point) { v3_cpp_obj_unref(comp_point); comp_point = nullptr; }
        if (ctrl_point) { v3_cpp_obj_unref(ctrl_point); ctrl_point = nullptr; }
        if (midi_map)   { v3_cpp_obj_unref(midi_map);   midi_map = nullptr; }
        if (processor)  { v3_cpp_obj_unref(processor);  processor = nullptr; }
        if (controller) {
            if (controller_separate) v3_cpp_obj_terminate(controller);
            v3_cpp_obj_unref(controller);
            controller = nullptr;
        }
        if (component) {
            v3_cpp_obj_terminate(component);
            v3_cpp_obj_unref(component);
            component = nullptr;
        }
        engine->close();
        audio_in.clear();
        audio_out.clear();
        midi_in_port.reset();
        ctrl_port.reset();
        ctrl_in = nullptr;
        midi_out_port.reset();
        if (factory) { v3_cpp_obj_unref(factory); factory = nullptr; }
        if (module_exit) { module_exit(); module_exit = nullptr; }
        if (lib) { dlclose(lib); lib = nullptr; }
        is_down.store(true);
    }

/****************************************************************
                    STATE
****************************************************************/

    // the state of the plugin is one file in dir: the processor, then the controller
    bool save_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec || !component) return false;
        midi_learn.save(dir);
        MemStream comp_s, ctrl_s;
        const bool have_comp = v3_cpp_obj(component)->get_state(component, comp_s.box()) == V3_OK;
        const bool have_ctrl = controller && controller_separate &&
                               v3_cpp_obj(controller)->get_state(controller, ctrl_s.box()) == V3_OK;
        std::ofstream f(fs::path(dir) / "state.vst3", std::ios::binary | std::ios::trunc);
        const char magic[8] = {'L', 'V', 'S', 'T', '3', 0, 1, 0};
        f.write(magic, 8);
        auto put = [&f](bool have, const std::vector<uint8_t>& d) {
            const uint64_t n = have ? d.size() : 0;
            f.write(reinterpret_cast<const char*>(&n), 8);
            if (n) f.write(reinterpret_cast<const char*>(d.data()), (std::streamsize)n);
        };
        put(have_comp, comp_s.data);
        put(have_ctrl, ctrl_s.data);
        return (bool)f;
    }

    bool restore_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        midi_learn.load(dir);
        namespace fs = std::filesystem;
        const fs::path file = fs::path(dir) / "state.vst3";
        if (!component || !fs::exists(file)) return true;
        std::ifstream f(file, std::ios::binary);
        char magic[8];
        if (!f.read(magic, 8) || std::memcmp(magic, "LVST3", 5) != 0) return false;
        auto get = [&f](std::vector<uint8_t>& d) {
            uint64_t n = 0;
            if (!f.read(reinterpret_cast<char*>(&n), 8) || n > (1ull << 31)) return false;
            d.resize((size_t)n);
            return n == 0 || (bool)f.read(reinterpret_cast<char*>(d.data()), (std::streamsize)n);
        };
        MemStream comp_s, ctrl_s;
        if (!get(comp_s.data) || !get(ctrl_s.data)) return false;
        bool ok = true;
        if (!comp_s.data.empty()) {
            ok = v3_cpp_obj(component)->set_state(component, comp_s.box()) == V3_OK;
            // the controller learns what the processor has now
            if (controller && controller_separate) {
                comp_s.pos = 0;
                v3_cpp_obj(controller)->set_component_state(controller, comp_s.box());
            }
        }
        if (controller && controller_separate && !ctrl_s.data.empty())
            v3_cpp_obj(controller)->set_state(controller, ctrl_s.box());
        refresh_values();
        return ok;
    }

private:
    // one VST3 audio bus: its channels, one engine port for each
    struct AudioBus {
        int32_t index = 0;
        int32_t channels = 0;
        std::string name;
        bool active = false;
        std::vector<std::unique_ptr<IDspPort>> ports;
        std::vector<IAudioPort*> chans;
    };

/****************************************************************
                    COM OBJECTS OF THE HOST
****************************************************************/

    template <class T> static T* object(void* self) { return *static_cast<T**>(self); }

    // the host application: the name, and the messages plugins send to each other
    struct AttrList;
    struct Message;

    struct AttrList : v3_attribute_list_cpp {
        struct Value {
            enum Kind { None, Int, Float, String, Binary } kind = None;
            int64_t i = 0;
            double f = 0;
            std::vector<int16_t> s;
            std::vector<uint8_t> b;
        };
        AttrList* box_ptr = this;
        std::atomic<int> refs{1};
        std::map<std::string, Value> values;
        AttrList() {
            query_interface = qi; ref = add_ref; unref = release;
            attrlist.set_int = set_int; attrlist.get_int = get_int;
            attrlist.set_float = set_float; attrlist.get_float = get_float;
            attrlist.set_string = set_string; attrlist.get_string = get_string;
            attrlist.set_binary = set_binary; attrlist.get_binary = get_binary;
        }
        void* iface() { return &box_ptr; }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_attribute_list_iid)) {
                ++object<AttrList>(self)->refs;
                *obj = self;
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void* self) { return (uint32_t)++object<AttrList>(self)->refs; }
        static uint32_t V3_API release(void* self) {
            AttrList* a = object<AttrList>(self);
            const int n = --a->refs;
            if (n == 0) delete a;
            return (uint32_t)n;
        }
        static v3_result V3_API set_int(void* self, const char* id, int64_t v) {
            auto& x = object<AttrList>(self)->values[id]; x = Value(); x.kind = Value::Int; x.i = v; return V3_OK;
        }
        static v3_result V3_API get_int(void* self, const char* id, int64_t* v) {
            auto& m = object<AttrList>(self)->values; auto it = m.find(id);
            if (it == m.end() || it->second.kind != Value::Int) return V3_INVALID_ARG;
            *v = it->second.i; return V3_OK;
        }
        static v3_result V3_API set_float(void* self, const char* id, double v) {
            auto& x = object<AttrList>(self)->values[id]; x = Value(); x.kind = Value::Float; x.f = v; return V3_OK;
        }
        static v3_result V3_API get_float(void* self, const char* id, double* v) {
            auto& m = object<AttrList>(self)->values; auto it = m.find(id);
            if (it == m.end() || it->second.kind != Value::Float) return V3_INVALID_ARG;
            *v = it->second.f; return V3_OK;
        }
        static v3_result V3_API set_string(void* self, const char* id, const int16_t* s) {
            auto& x = object<AttrList>(self)->values[id]; x = Value(); x.kind = Value::String;
            while (s && *s) x.s.push_back(*s++);
            x.s.push_back(0);
            return V3_OK;
        }
        static v3_result V3_API get_string(void* self, const char* id, int16_t* s, uint32_t size) {
            auto& m = object<AttrList>(self)->values; auto it = m.find(id);
            if (it == m.end() || it->second.kind != Value::String || size == 0) return V3_INVALID_ARG;
            const size_t n = std::min<size_t>(it->second.s.size(), size / 2);   // size is in bytes
            std::memcpy(s, it->second.s.data(), n * 2);
            if (n) s[n - 1] = 0;
            return V3_OK;
        }
        static v3_result V3_API set_binary(void* self, const char* id, const void* d, uint32_t size) {
            auto& x = object<AttrList>(self)->values[id]; x = Value(); x.kind = Value::Binary;
            x.b.assign(static_cast<const uint8_t*>(d), static_cast<const uint8_t*>(d) + size);
            return V3_OK;
        }
        static v3_result V3_API get_binary(void* self, const char* id, const void** d, uint32_t* size) {
            auto& m = object<AttrList>(self)->values; auto it = m.find(id);
            if (it == m.end() || it->second.kind != Value::Binary) return V3_INVALID_ARG;
            *d = it->second.b.data(); *size = (uint32_t)it->second.b.size(); return V3_OK;
        }
    };

    struct Message : v3_message_cpp {
        Message* box_ptr = this;
        std::atomic<int> refs{1};
        std::string id;
        AttrList* attrs = new AttrList;
        Message() {
            query_interface = qi; ref = add_ref; unref = release;
            msg.get_message_id = get_id; msg.set_message_id = set_id; msg.get_attributes = get_attrs;
        }
        ~Message() { v3_cpp_obj_unref(reinterpret_cast<v3_attribute_list**>(attrs->iface())); }
        void* iface() { return &box_ptr; }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_message_iid)) {
                ++object<Message>(self)->refs;
                *obj = self;
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void* self) { return (uint32_t)++object<Message>(self)->refs; }
        static uint32_t V3_API release(void* self) {
            Message* m = object<Message>(self);
            const int n = --m->refs;
            if (n == 0) delete m;
            return (uint32_t)n;
        }
        static const char* V3_API get_id(void* self) { return object<Message>(self)->id.c_str(); }
        static void V3_API set_id(void* self, const char* id) { object<Message>(self)->id = id ? id : ""; }
        static v3_attribute_list** V3_API get_attrs(void* self) {
            return reinterpret_cast<v3_attribute_list**>(object<Message>(self)->attrs->iface());
        }
    };

    struct HostApp : v3_host_application_cpp {
        HostApp* box_ptr = this;
        void init(Vst3Host*) {
            query_interface = qi; ref = add_ref; unref = release;
            app.get_name = get_name; app.create_instance = create_instance;
        }
        void* iface() { return &box_ptr; }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_host_application_iid)) {
                *obj = self;
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void*) { return 1; }          // lives as long as the host
        static uint32_t V3_API release(void*) { return 1; }
        static v3_result V3_API get_name(void*, v3_str_128 name) {
            const char* n = "Luma";
            int i = 0;
            for (; n[i] && i < 127; ++i) name[i] = (int16_t)n[i];
            name[i] = 0;
            return V3_OK;
        }
        static v3_result V3_API create_instance(void*, v3_tuid cid, v3_tuid iid, void** obj) {
            if (v3_tuid_match(cid, v3_message_iid) && v3_tuid_match(iid, v3_message_iid)) {
                *obj = (new Message)->iface();
                return V3_OK;
            }
            if (v3_tuid_match(cid, v3_attribute_list_iid) && v3_tuid_match(iid, v3_attribute_list_iid)) {
                *obj = (new AttrList)->iface();
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NOT_IMPLEMENTED;
        }
    };

    // the plugin tells what the user does with its GUI
    struct Handler : v3_component_handler_cpp {
        Handler* box_ptr = this;
        Vst3Host* host = nullptr;
        void init(Vst3Host* h) {
            host = h;
            query_interface = qi; ref = add_ref; unref = release;
            comp.begin_edit = begin_edit; comp.perform_edit = perform_edit;
            comp.end_edit = end_edit; comp.restart_component = restart;
        }
        void* iface() { return &box_ptr; }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj);
        static uint32_t V3_API add_ref(void*) { return 1; }
        static uint32_t V3_API release(void*) { return 1; }
        static v3_result V3_API begin_edit(void*, v3_param_id) { return V3_OK; }
        static v3_result V3_API end_edit(void*, v3_param_id) { return V3_OK; }
        static v3_result V3_API perform_edit(void* self, v3_param_id id, double v) {
            object<Handler>(self)->host->plugin_edited(id, v);
            return V3_OK;
        }
        static v3_result V3_API restart(void* self, int32_t flags) {
            Vst3Host* h = object<Handler>(self)->host;
            if (flags & V3_RESTART_LATENCY_CHANGED) h->latency_changed.store(true);
            if (flags & V3_RESTART_PARAM_VALUES_CHANGED) h->values_changed.store(true);
            if (flags & (V3_RESTART_RELOAD_COMPONENT | V3_RESTART_IO_CHANGED))
                fprintf(stderr, "Vst3Host: the plugin wants to change its buses, not supported\n");
            return V3_OK;
        }
    };

    struct Handler2 : v3_component_handler2_cpp {
        Handler2* box_ptr = this;
        void init(Vst3Host*) {
            query_interface = qi; ref = add_ref; unref = release;
            comp2.set_dirty = [](void*, v3_bool) -> v3_result { return V3_OK; };
            comp2.request_open_editor = [](void*, const char*) -> v3_result { return V3_NOT_IMPLEMENTED; };
            comp2.start_group_edit = [](void*) -> v3_result { return V3_OK; };
            comp2.finish_group_edit = [](void*) -> v3_result { return V3_OK; };
        }
        void* iface() { return &box_ptr; }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_component_handler2_iid)) {
                *obj = self;
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void*) { return 1; }
        static uint32_t V3_API release(void*) { return 1; }
    };

    // the run loop of the host: the GUI of the plugin asks the frame for it
    struct RunLoop : v3_run_loop_cpp {
        RunLoop* box_ptr = this;
        Vst3Host* host = nullptr;
        void init(Vst3Host* h) {
            host = h;
            query_interface = qi; ref = add_ref; unref = release;
            loop.register_event_handler = reg_fd; loop.unregister_event_handler = unreg_fd;
            loop.register_timer = reg_timer; loop.unregister_timer = unreg_timer;
        }
        void* iface() { return &box_ptr; }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_run_loop_iid)) {
                *obj = self;
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void*) { return 1; }
        static uint32_t V3_API release(void*) { return 1; }
        static v3_result V3_API reg_fd(void* self, v3_event_handler** h, int fd) {
            if (!h) return V3_INVALID_ARG;
            Vst3Host* s = object<RunLoop>(self)->host;
            v3_cpp_obj_ref(h);                       // until it is unregistered
            std::lock_guard<std::mutex> l(s->io_mtx);
            s->fds.push_back({h, fd});
            return V3_OK;
        }
        static v3_result V3_API unreg_fd(void* self, v3_event_handler** h) {
            Vst3Host* s = object<RunLoop>(self)->host;
            std::lock_guard<std::mutex> l(s->io_mtx);
            bool found = false;
            for (auto it = s->fds.begin(); it != s->fds.end();) {
                if (it->h == h) { v3_cpp_obj_unref(it->h); it = s->fds.erase(it); found = true; }
                else ++it;
            }
            return found ? V3_OK : V3_INVALID_ARG;
        }
        static v3_result V3_API reg_timer(void* self, v3_timer_handler** h, uint64_t ms) {
            if (!h) return V3_INVALID_ARG;
            Vst3Host* s = object<RunLoop>(self)->host;
            v3_cpp_obj_ref(h);
            std::lock_guard<std::mutex> l(s->io_mtx);
            s->timers.push_back({h, ms < 1 ? 16 : ms, std::chrono::steady_clock::now()});
            return V3_OK;
        }
        static v3_result V3_API unreg_timer(void* self, v3_timer_handler** h) {
            Vst3Host* s = object<RunLoop>(self)->host;
            std::lock_guard<std::mutex> l(s->io_mtx);
            bool found = false;
            for (auto it = s->timers.begin(); it != s->timers.end();) {
                if (it->h == h) { v3_cpp_obj_unref(it->h); it = s->timers.erase(it); found = true; }
                else ++it;
            }
            return found ? V3_OK : V3_INVALID_ARG;
        }
    };

    // the frame of the GUI: the plugin wants another size, and asks for the run loop
    struct Frame : v3_plugin_frame_cpp {
        Frame* box_ptr = this;
        Vst3Host* host = nullptr;
        void init(Vst3Host* h) {
            host = h;
            query_interface = qi; ref = add_ref; unref = release;
            frame.resize_view = resize_view;
        }
        void* iface() { return &box_ptr; }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            Frame* f = object<Frame>(self);
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_plugin_frame_iid)) {
                *obj = self;
                return V3_OK;
            }
            if (v3_tuid_match(iid, v3_run_loop_iid)) {
                *obj = f->host->run_loop.iface();
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void*) { return 1; }
        static uint32_t V3_API release(void*) { return 1; }
        static v3_result V3_API resize_view(void* self, v3_plugin_view**, v3_view_rect* r) {
            Vst3Host* h = object<Frame>(self)->host;
            const int32_t w = r->right - r->left, hh = r->bottom - r->top;
            if (w <= 0 || hh <= 0 || !h->has_gui.load()) return V3_INVALID_ARG;
            h->req_w.store((uint32_t)w);
            h->req_h.store((uint32_t)hh);
            h->request_resize.store(true);
            return V3_OK;
        }
    };

    // a memory stream for the state
    struct MemStream : v3_bstream_cpp {
        MemStream* box_ptr = this;
        std::vector<uint8_t> data;
        int64_t pos = 0;
        MemStream() {
            query_interface = qi; ref = add_ref; unref = release;
            stream.read = read; stream.write = write; stream.seek = seek; stream.tell = tell;
        }
        v3_bstream** box() { return reinterpret_cast<v3_bstream**>(&box_ptr); }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_bstream_iid)) {
                *obj = self;
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void*) { return 1; }          // lives on the stack of the caller
        static uint32_t V3_API release(void*) { return 1; }
        static v3_result V3_API read(void* self, void* buf, int32_t n, int32_t* got) {
            MemStream* s = object<MemStream>(self);
            const int64_t left = (int64_t)s->data.size() - s->pos;
            const int32_t c = (int32_t)std::max<int64_t>(0, std::min<int64_t>(n, left));
            if (c) std::memcpy(buf, s->data.data() + s->pos, (size_t)c);
            s->pos += c;
            if (got) *got = c;
            return V3_OK;
        }
        static v3_result V3_API write(void* self, void* buf, int32_t n, int32_t* put) {
            MemStream* s = object<MemStream>(self);
            if (n < 0) return V3_INVALID_ARG;
            if ((size_t)(s->pos + n) > s->data.size()) s->data.resize((size_t)(s->pos + n));
            if (n) std::memcpy(s->data.data() + s->pos, buf, (size_t)n);
            s->pos += n;
            if (put) *put = n;
            return V3_OK;
        }
        static v3_result V3_API seek(void* self, int64_t p, int32_t mode, int64_t* res) {
            MemStream* s = object<MemStream>(self);
            int64_t np = mode == V3_SEEK_SET ? p : mode == V3_SEEK_CUR ? s->pos + p : (int64_t)s->data.size() + p;
            if (np < 0) return V3_INVALID_ARG;
            s->pos = np;
            if (res) *res = np;
            return V3_OK;
        }
        static v3_result V3_API tell(void* self, int64_t* p) {
            *p = object<MemStream>(self)->pos;
            return V3_OK;
        }
    };

    // the events of one block, in and out; fixed size, process() allocates nothing
    struct EventList : v3_event_list_cpp {
        static constexpr int MAX = 2048;
        EventList* box_ptr = this;
        std::vector<v3_event> ev;
        int count = 0;
        void init() {
            ev.assign(MAX, v3_event{});
            query_interface = qi; ref = add_ref; unref = release;
            list.get_event_count = get_count; list.get_event = get_event; list.add_event = add_event;
        }
        void* iface() { return &box_ptr; }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_event_list_iid)) {
                *obj = self;
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void*) { return 1; }
        static uint32_t V3_API release(void*) { return 1; }
        static uint32_t V3_API get_count(void* self) { return (uint32_t)object<EventList>(self)->count; }
        static v3_result V3_API get_event(void* self, int32_t i, v3_event* e) {
            EventList* l = object<EventList>(self);
            if (i < 0 || i >= l->count) return V3_INVALID_ARG;
            *e = l->ev[(size_t)i];
            return V3_OK;
        }
        static v3_result V3_API add_event(void* self, v3_event* e) {
            EventList* l = object<EventList>(self);
            if (l->count >= MAX) return V3_NOMEM;
            l->ev[(size_t)l->count++] = *e;
            return V3_OK;
        }
    };

    // the parameter changes of one block: a queue for every parameter that changed
    struct ParamQueue : v3_param_value_queue_cpp {
        static constexpr int POINTS = 8;
        ParamQueue* box_ptr = this;
        v3_param_id id = 0;
        int count = 0;
        int32_t offset[POINTS];
        double value[POINTS];
        ParamQueue() {
            query_interface = qi; ref = add_ref; unref = release;
            queue.get_param_id = get_id; queue.get_point_count = get_count;
            queue.get_point = get_point; queue.add_point = add_point;
        }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_param_value_queue_iid)) {
                *obj = self;
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void*) { return 1; }
        static uint32_t V3_API release(void*) { return 1; }
        static v3_param_id V3_API get_id(void* self) { return object<ParamQueue>(self)->id; }
        static int32_t V3_API get_count(void* self) { return object<ParamQueue>(self)->count; }
        static v3_result V3_API get_point(void* self, int32_t i, int32_t* off, double* v) {
            ParamQueue* q = object<ParamQueue>(self);
            if (i < 0 || i >= q->count) return V3_INVALID_ARG;
            *off = q->offset[i]; *v = q->value[i];
            return V3_OK;
        }
        static v3_result V3_API add_point(void* self, int32_t off, double v, int32_t* idx) {
            ParamQueue* q = object<ParamQueue>(self);
            if (q->count >= POINTS) { q->value[POINTS - 1] = v; q->offset[POINTS - 1] = off; return V3_NOMEM; }
            q->offset[q->count] = off; q->value[q->count] = v;
            if (idx) *idx = q->count;
            ++q->count;
            return V3_OK;
        }
    };

    struct ParamChanges : v3_param_changes_cpp {
        static constexpr int MAX = 256;
        ParamChanges* box_ptr = this;
        std::vector<ParamQueue> q = std::vector<ParamQueue>(MAX);
        int count = 0;
        void init() {
            query_interface = qi; ref = add_ref; unref = release;
            changes.get_param_count = get_count; changes.get_param_data = get_data;
            changes.add_param_data = add_data;
        }
        void clear() { count = 0; }
        void* iface() { return &box_ptr; }
        // the value of a parameter at the start of the block
        bool add(v3_param_id id, double v, int32_t offset = 0) {
            for (int i = 0; i < count; ++i)
                if (q[(size_t)i].id == id) return q[(size_t)i].count < ParamQueue::POINTS &&
                                                  ParamQueue::add_point(&q[(size_t)i].box_ptr, offset, v, nullptr) == V3_OK;
            if (count >= MAX) return false;
            ParamQueue& n = q[(size_t)count++];
            n.id = id; n.count = 0;
            return ParamQueue::add_point(&n.box_ptr, offset, v, nullptr) == V3_OK;
        }
        static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_param_changes_iid)) {
                *obj = self;
                return V3_OK;
            }
            *obj = nullptr;
            return V3_NO_INTERFACE;
        }
        static uint32_t V3_API add_ref(void*) { return 1; }
        static uint32_t V3_API release(void*) { return 1; }
        static int32_t V3_API get_count(void* self) { return object<ParamChanges>(self)->count; }
        static v3_param_value_queue** V3_API get_data(void* self, int32_t i) {
            ParamChanges* c = object<ParamChanges>(self);
            if (i < 0 || i >= c->count) return nullptr;
            return reinterpret_cast<v3_param_value_queue**>(&c->q[(size_t)i].box_ptr);
        }
        static v3_param_value_queue** V3_API add_data(void* self, const v3_param_id* id, int32_t* idx) {
            ParamChanges* c = object<ParamChanges>(self);
            for (int i = 0; i < c->count; ++i)
                if (c->q[(size_t)i].id == *id) {
                    if (idx) *idx = i;
                    return reinterpret_cast<v3_param_value_queue**>(&c->q[(size_t)i].box_ptr);
                }
            if (c->count >= MAX) return nullptr;
            ParamQueue& n = c->q[(size_t)c->count];
            n.id = *id; n.count = 0;
            if (idx) *idx = c->count;
            ++c->count;
            return reinterpret_cast<v3_param_value_queue**>(&n.box_ptr);
        }
    };

/****************************************************************
                    LOAD
****************************************************************/

    static std::string utf8(const int16_t* s, size_t max) {
        std::string r;
        for (size_t i = 0; i < max && s[i]; ++i) {
            uint32_t c = (uint16_t)s[i];
            if (c >= 0xD800 && c < 0xDC00 && i + 1 < max && (uint16_t)s[i + 1] >= 0xDC00) {
                c = 0x10000 + ((c - 0xD800) << 10) + ((uint16_t)s[i + 1] - 0xDC00);
                ++i;
            }
            if (c < 0x80) r += (char)c;
            else if (c < 0x800) { r += (char)(0xC0 | (c >> 6)); r += (char)(0x80 | (c & 0x3F)); }
            else if (c < 0x10000) { r += (char)(0xE0 | (c >> 12)); r += (char)(0x80 | ((c >> 6) & 0x3F)); r += (char)(0x80 | (c & 0x3F)); }
            else { r += (char)(0xF0 | (c >> 18)); r += (char)(0x80 | ((c >> 12) & 0x3F)); r += (char)(0x80 | ((c >> 6) & 0x3F)); r += (char)(0x80 | (c & 0x3F)); }
        }
        return r;
    }

    // the bundle: the given one; when it is gone or has no such class, the scanner finds it by the id
    bool open_module(const PluginRef& ref) {
        std::vector<std::string> candidates;
        if (!ref.path.empty()) candidates.push_back(ref.path);
        bool scanned = false;
        for (size_t i = 0; i < candidates.size() || !scanned; ++i) {
            if (i == candidates.size()) {
                scanned = true;
                for (const Vst3PluginInfo& p : Vst3Scanner().scan())
                    if (p.id == ref.id && std::find(candidates.begin(), candidates.end(), p.path) == candidates.end())
                        candidates.push_back(p.path);
                if (i == candidates.size()) break;
            }
            if (open_file(candidates[i])) return true;
        }
        fprintf(stderr, "Vst3Host: no file found for \"%s\"\n", ref.id.c_str());
        return false;
    }

    bool open_file(const std::string& bundle) {
        const std::string file = Vst3Scanner::module_file(bundle);
        if (file.empty()) return false;
        const bool loaded = module_loaded(file);
        void* l = dlopen(file.c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (!l) return false;
        typedef bool (*EntryFn)(void*);
        typedef bool (*ExitFn)();
        typedef void* (*FactoryFn)();
        auto entry = reinterpret_cast<EntryFn>(dlsym(l, "ModuleEntry"));
        auto exitf = reinterpret_cast<ExitFn>(dlsym(l, "ModuleExit"));
        auto getf  = reinterpret_cast<FactoryFn>(dlsym(l, "GetPluginFactory"));
        if (!getf || (entry && !entry(l))) { dlclose(l); return false; }
        v3_plugin_factory** fac = static_cast<v3_plugin_factory**>(getf());
        bool found = false;
        if (fac) {
            const int32_t n = v3_cpp_obj(fac)->num_classes(fac);
            for (int32_t i = 0; i < n && !found; ++i) {
                v3_class_info ci;
                std::memset(&ci, 0, sizeof(ci));
                if (v3_cpp_obj(fac)->get_class_info(fac, i, &ci) != V3_OK) continue;
                found = std::strcmp(ci.category, "Audio Module Class") == 0 && v3_tuid_match(ci.class_id, class_id);
                if (found) plugin_name = utf8_ascii(ci.name, sizeof(ci.name));
            }
        }
        if (!found) {
            if (fac) v3_cpp_obj_unref(fac);
            if (exitf && !loaded) exitf();
            dlclose(l);
            return false;
        }
        lib = l;
        module_exit = loaded ? nullptr : exitf;
        factory = fac;
        plugin_path = bundle;
        return true;
    }

    static std::string utf8_ascii(const char* s, size_t max) {
        size_t n = 0;
        while (n < max && s[n]) ++n;
        return std::string(s, n);
    }

    // the component, the controller (in the same object or another one) and their connection
    bool create_plugin() {
        void* obj = nullptr;
        if (v3_cpp_obj(factory)->create_instance(factory, class_id, v3_component_iid, &obj) != V3_OK || !obj)
            return false;
        component = static_cast<v3_component**>(obj);
        v3_funknown** ctx = reinterpret_cast<v3_funknown**>(host_app.iface());
        if (v3_cpp_obj_initialize(component, ctx) != V3_OK) {
            v3_cpp_obj_unref(component);
            component = nullptr;
            return false;
        }
        if (v3_cpp_obj_query_interface(component, v3_audio_processor_iid, &processor) != V3_OK || !processor)
            return false;

        // a controller in the same object, else the class it names
        if (v3_cpp_obj_query_interface(component, v3_edit_controller_iid, &controller) == V3_OK && controller) {
            controller_separate = false;
        } else {
            controller = nullptr;
            v3_tuid cid;
            std::memset(cid, 0, sizeof(cid));
            if (v3_cpp_obj(component)->get_controller_class_id(component, cid) == V3_OK) {
                void* c = nullptr;
                if (v3_cpp_obj(factory)->create_instance(factory, cid, v3_edit_controller_iid, &c) == V3_OK && c) {
                    controller = static_cast<v3_edit_controller**>(c);
                    controller_separate = true;
                    if (v3_cpp_obj_initialize(controller, ctx) != V3_OK) {
                        v3_cpp_obj_unref(controller);
                        controller = nullptr;
                    }
                }
            }
        }
        if (controller) {
            v3_cpp_obj_query_interface(component, v3_connection_point_iid, &comp_point);
            v3_cpp_obj_query_interface(controller, v3_connection_point_iid, &ctrl_point);
            if (comp_point && ctrl_point) {
                // what the component sends reaches the controller in the UI thread
                proxy.open(ctrl_point);
                v3_cpp_obj(comp_point)->connect(comp_point, proxy.iface());
                v3_cpp_obj(ctrl_point)->connect(ctrl_point, comp_point);
            }
            v3_cpp_obj(controller)->set_component_handler(controller,
                reinterpret_cast<v3_component_handler**>(handler.iface()));
            // the controller starts with what the processor has
            if (controller_separate) {
                MemStream s;
                if (v3_cpp_obj(component)->get_state(component, s.box()) == V3_OK) {
                    s.pos = 0;
                    v3_cpp_obj(controller)->set_component_state(controller, s.box());
                }
            }
            v3_cpp_obj_query_interface(controller, v3_midi_mapping_iid, &midi_map);
        }
        return true;
    }

    bool init_engine() {
        if (plugin_name.empty()) plugin_name = plugin_id;
        if (!engine->open(plugin_name)) return false;
        sample_rate = engine->sample_rate() ? engine->sample_rate() : 48000;
        max_frames = std::max<uint32_t>(MAX_BLOCK_LENGTH, engine->buffer_size());
        engine->set_process_callback(&Vst3Host::process_wrapper, this);
        return true;
    }

/****************************************************************
                    BUSES AND PORTS
****************************************************************/

    static std::string clean(const std::string& s) {
        std::string r = s;
        for (char& c : r)
            if (!isalnum((unsigned char)c) && c != '_') c = '_';
        return r;
    }

    // read the buses, activate the main ones and the ones that are active by default
    // Which channel counts do the main buses take? Stereo and quad are asked for,
    // VST3 tells only what is set. Then the wanted one is set, else the default stays.
    // The component is not active here.
    bool init_layout() {
        int32_t count[2];
        std::vector<v3_speaker_arrangement> start[2];
        for (int dir = V3_INPUT; dir <= V3_OUTPUT; ++dir) {
            count[dir] = v3_cpp_obj(component)->get_bus_count(component, V3_AUDIO, dir);
            start[dir].assign((size_t)std::max<int32_t>(0, count[dir]), 0);
            for (int32_t i = 0; i < count[dir]; ++i)
                if (v3_cpp_obj(processor)->get_bus_arrangement(processor, dir, i, &start[dir][i]) != V3_OK)
                    return true;        // no choice then
        }
        auto channels = [](v3_speaker_arrangement a) {
            int n = 0;
            for (; a; a &= a - 1) ++n;
            return n;
        };
        auto set = [&](std::vector<v3_speaker_arrangement> in, std::vector<v3_speaker_arrangement> out) {
            return v3_cpp_obj(processor)->set_bus_arrangements(processor, in.data(), count[V3_INPUT],
                                                               out.data(), count[V3_OUTPUT]) == V3_OK;
        };
        auto main_channels = [&](int dir) {
            v3_speaker_arrangement a = 0;
            if (count[dir] > 0) v3_cpp_obj(processor)->get_bus_arrangement(processor, dir, 0, &a);
            return channels(a);
        };
        auto name = [&]() { return std::to_string(main_channels(V3_INPUT)) + "/" + std::to_string(main_channels(V3_OUTPUT)); };
        const v3_speaker_arrangement stereo = V3_SPEAKER_L | V3_SPEAKER_R;
        const v3_speaker_arrangement quad = stereo | V3_SPEAKER_LS | V3_SPEAKER_RS;

        const std::string initial = name();
        std::vector<std::pair<std::string, std::pair<v3_speaker_arrangement, v3_speaker_arrangement>>> found;
        for (v3_speaker_arrangement in : {stereo, quad})
            for (v3_speaker_arrangement out : {stereo, quad}) {
                auto i = start[V3_INPUT], o = start[V3_OUTPUT];
                if (!i.empty()) i[0] = in;
                if (!o.empty()) o[0] = out;
                if ((i.empty() && o.empty()) || !set(i, o)) continue;
                const std::string n = name();
                const std::string asked = std::to_string(i.empty() ? 0 : channels(in)) + "/"
                                        + std::to_string(o.empty() ? 0 : channels(out));
                bool known = false;
                for (auto& f : found) known = known || f.first == n;
                if (n == asked && !known) found.push_back({n, {in, out}});
            }
        set(start[V3_INPUT], start[V3_OUTPUT]);

        current_layout = initial;
        for (auto& f : found) {
            if (f.first != wanted_layout || wanted_layout == initial) continue;
            auto i = start[V3_INPUT], o = start[V3_OUTPUT];
            if (!i.empty()) i[0] = f.second.first;
            if (!o.empty()) o[0] = f.second.second;
            if (set(i, o)) current_layout = name();
        }
        if (found.size() > 1)
            for (auto& f : found) layouts.push_back(f.first);
        return true;
    }

    bool init_buses() {
        for (int dir = V3_INPUT; dir <= V3_OUTPUT; ++dir) {
            auto& dst = dir == V3_INPUT ? audio_in : audio_out;
            const int32_t n = v3_cpp_obj(component)->get_bus_count(component, V3_AUDIO, dir);
            for (int32_t i = 0; i < n; ++i) {
                v3_bus_info info;
                std::memset(&info, 0, sizeof(info));
                if (v3_cpp_obj(component)->get_bus_info(component, V3_AUDIO, dir, i, &info) != V3_OK) return false;
                AudioBus b;
                b.index = i;
                b.channels = info.channel_count;
                b.name = utf8(info.bus_name, 128);
                b.active = info.bus_type == V3_MAIN || info.bus_type == V3_AUX || (info.flags & V3_DEFAULT_ACTIVE);
                v3_cpp_obj(component)->activate_bus(component, V3_AUDIO, dir, i, b.active);
                dst.push_back(std::move(b));
            }
            // the event (MIDI) bus
            if (v3_cpp_obj(component)->get_bus_count(component, V3_EVENT, dir) > 0) {
                v3_cpp_obj(component)->activate_bus(component, V3_EVENT, dir, 0, true);
                (dir == V3_INPUT ? has_event_in : has_event_out) = true;
            }
        }
        return true;
    }

    bool init_ports() {
        for (int in = 1; in >= 0; --in) {
            auto& buses = in ? audio_in : audio_out;
            std::vector<std::string> used;
            for (AudioBus& b : buses) {
                if (!b.active) continue;
                for (int32_t c = 0; c < b.channels; ++c) {
                    std::string base = in ? "in" : "out";
                    if (b.index > 0) base += "_" + (b.name.empty() ? std::to_string(b.index + 1) : clean(b.name));
                    if (b.channels == 2) base += c == 0 ? "_L" : "_R";
                    else if (b.channels > 2) base += "_" + std::to_string(c + 1);
                    std::string n = base;
                    for (int k = 2; std::find(used.begin(), used.end(), n) != used.end(); ++k)
                        n = base + "_" + std::to_string(k);
                    used.push_back(n);
                    auto port = engine->create_audio_port(n, in);
                    auto* a = dynamic_cast<IAudioPort*>(port.get());
                    if (!a) return false;
                    b.chans.push_back(a);
                    b.ports.push_back(std::move(port));
                }
            }
        }
        if (has_event_in) {
            midi_in_port = engine->create_midi_port("midi_in", true);
            midi_in = dynamic_cast<IMidiPort*>(midi_in_port.get());
        }
        if (has_event_out) {
            midi_out_port = engine->create_midi_port("midi_out", false);
            midi_out = dynamic_cast<IMidiPort*>(midi_out_port.get());
        }
        // the buffers the plugin gets in every block, filled once
        auto prepare = [](std::vector<AudioBus>& buses, std::vector<v3_audio_bus_buffers>& bufs,
                          std::vector<std::vector<float*>>& ptrs) {
            bufs.assign(buses.size(), v3_audio_bus_buffers{});
            ptrs.assign(buses.size(), {});
            for (size_t i = 0; i < buses.size(); ++i) {
                ptrs[i].assign(buses[i].chans.size(), nullptr);
                bufs[i].num_channels = (int32_t)buses[i].chans.size();   // an inactive bus has none
                bufs[i].channel_buffers_32 = ptrs[i].data();
            }
        };
        prepare(audio_in, in_bufs, in_ptrs);
        prepare(audio_out, out_bufs, out_ptrs);
        size_t in_chans = 0;
        for (const auto& b : audio_in) in_chans += b.chans.size();
        scratch.assign(in_chans, std::vector<float>(max_frames, 0.0f));
        return true;
    }

    bool activate_plugin() {
        if (v3_cpp_obj(processor)->can_process_sample_size(processor, V3_SAMPLE_32) != V3_OK) {
            fprintf(stderr, "Vst3Host: \"%s\" can not process 32 bit samples\n", plugin_name.c_str());
            return false;
        }
        v3_process_setup setup;
        setup.process_mode = V3_REALTIME;
        setup.symbolic_sample_size = V3_SAMPLE_32;
        setup.max_block_size = (int32_t)max_frames;
        setup.sample_rate = (double)sample_rate;
        if (v3_cpp_obj(processor)->setup_processing(processor, &setup) != V3_OK) return false;
        if (v3_cpp_obj(component)->set_active(component, true) != V3_OK) return false;
        active = true;
        proc_ctx.sample_rate = (double)sample_rate;
        proc_ctx.bpm = 120.0;
        proc_ctx.time_sig_numerator = 4;
        proc_ctx.time_sig_denom = 4;
        proc_ctx.state = V3_PROCESS_CTX_TEMPO_VALID | V3_PROCESS_CTX_TIME_SIG_VALID | V3_PROCESS_CTX_PROJECT_TIME_VALID;
        update_latency();
        return true;
    }

    void update_latency() {
        if (processor) engine->set_latency(v3_cpp_obj(processor)->get_latency_samples(processor));
    }

/****************************************************************
                    GUI
****************************************************************/

    // embed the view of the controller (X11, no floating window) into a window
    void init_gui() {
        if (!window_factory || !controller) return;
        v3_plugin_view** v = v3_cpp_obj(controller)->create_view(controller, "editor");
        if (!v) return;
        if (v3_cpp_obj(v)->is_platform_type_supported(v, V3_VIEW_PLATFORM_TYPE_X11) != V3_OK) {
            fprintf(stderr, "Vst3Host: \"%s\" has no embedded X11 GUI\n", plugin_name.c_str());
            v3_cpp_obj_unref(v);
            return;
        }
        view = v;
        v3_view_rect r{0, 0, 640, 480};
        if (v3_cpp_obj(view)->get_size(view, &r) != V3_OK || r.right - r.left <= 0 || r.bottom - r.top <= 0)
            r = v3_view_rect{0, 0, 640, 480};
        const int w = r.right - r.left, h = r.bottom - r.top;
        can_resize = v3_cpp_obj(view)->can_resize(view) == V3_OK;
        last_w = (uint32_t)w;
        last_h = (uint32_t)h;

        window = window_factory();
        if (!window || !window->create(w, h, plugin_name)) { drop_gui(); return; }
        window->set_resize_callback([this](int nw, int nh) {
            user_w.store((uint32_t)nw);
            user_h.store((uint32_t)nh);
            user_resize.store(true);
        });
        window->set_hidden_callback([this]() { if (shown.load()) user_hidden.store(true); });
        if (has_start_geo) {
            UiGeometry gg;
            gg.x = start_geo.x; gg.y = start_geo.y; gg.w = start_geo.w; gg.h = start_geo.h;
            window->set_start_geometry(gg);
        }
        // the frame first: the GUI asks it for the run loop while it is attached
        v3_cpp_obj(view)->set_frame(view, reinterpret_cast<v3_plugin_frame**>(frame.iface()));
        if (v3_cpp_obj(view)->attached(view, reinterpret_cast<void*>(window->native()), V3_VIEW_PLATFORM_TYPE_X11) != V3_OK) {
            fprintf(stderr, "Vst3Host: \"%s\" did not attach its GUI\n", plugin_name.c_str());
            drop_gui();
            return;
        }
        v3_cpp_obj(view)->on_size(view, &r);
        attach_params();
        attach_layouts();
        has_gui.store(true);
        if (!start_hidden) show_gui();
    }

    // MIDI learn works without a MIDI input of the plugin too
    void init_midi_learn() {
        std::vector<HostActions::CtrlInfo> list;
        list_controls(list);
        midi_learn.set_params(list);
        if (list.empty() || !(!midi_in)) return;
        ctrl_port = engine->create_midi_port("midi_in", true);
        ctrl_in = dynamic_cast<IMidiPort*>(ctrl_port.get());
    }

    ParamModel param_model() {
        ParamModel m;
        m.midi = &midi_learn;
        list_controls(m.params);
        m.get = [this](uint32_t port) { return get_control(port); };
        m.set = [this](uint32_t port, float v) { set_control(port, v); };
        m.text = [this](uint32_t port, float v) { return param_text(port, v); };
        return m;
    }

    // the window of the plugin GUI gets the list of the parameters beside it
    void attach_params() {
        if (!param_window_factory || !window) return;
        ParamModel m = param_model();
        if (!m.params.empty()) window->attach_param_window(param_window_factory(std::move(m)));
    }

    // the choice of the channel layout in the header of the window
    void attach_layouts() {
        if (!window || layouts.size() < 2 || !actions_->request_layout) return;
        window->set_layouts(layouts, current_layout, [this](const std::string& l) {
            if (actions_->request_layout) actions_->request_layout(action_name, l);
        });
    }

    // no GUI of the plugin: the editor of the application, when it has one
    void init_param_window() {
        if (!param_window_factory || has_gui.load()) return;
        ParamModel m = param_model();
        if (m.params.empty()) return;
        const int w = 560;
        window = param_window_factory(std::move(m));
        if (!window) return;
        const int h = window->preferred_height() > 0 ? window->preferred_height() : 600;
        if (!window->create(w, h, plugin_name)) { window.reset(); return; }
        window->set_hidden_callback([this]() { if (shown.load()) user_hidden.store(true); });
        if (has_start_geo) {
            UiGeometry gg;
            gg.x = start_geo.x; gg.y = start_geo.y; gg.w = start_geo.w; gg.h = start_geo.h;
            window->set_start_geometry(gg);
        }
        attach_layouts();
        generic = true;
        has_gui.store(true);
        if (!start_hidden) show_gui();
    }

    void show_gui() {
        if (!window || (!view && !generic)) return;
        window->set_transient_for(actions_->owner());
        window->show();
        shown.store(true);
        window->is_resizeable(can_resize);
    }

    void hide_gui() {
        if (!window || (!view && !generic)) return;
        shown.store(false);                 // before the window reports that it was hidden
        window->hide();
    }

    // the GUI half built: give it up and run without
    void drop_gui() {
        has_gui.store(false);
        if (view) {
            v3_cpp_obj(view)->removed(view);
            v3_cpp_obj(view)->set_frame(view, nullptr);
            v3_cpp_obj_unref(view);
            view = nullptr;
        }
        if (window) { window->destroy(); window.reset(); }
        generic = false;
        clear_run_loop();
    }

    // the view goes before the controller, the window after the view
    void close_gui() {
        shown.store(false);
        drop_gui();
    }

    void clear_run_loop() {
        std::lock_guard<std::mutex> l(io_mtx);
        for (auto& t : timers) v3_cpp_obj_unref(t.h);
        for (auto& f : fds) v3_cpp_obj_unref(f.h);
        timers.clear();
        fds.clear();
    }

    // what other threads asked for, in the thread of runUi()
    void service_gui() {
        if (!window || (!view && !generic)) return;
        window->pump();
        if (user_hidden.exchange(false) && shown.load()) {
            // the user closed the window: with exit on close the instance ends
            shown.store(false);
            if (exit_on_close) request_shutdown();
        }
        const int want = want_visible.exchange(0);
        if (want == 1 && !shown.load()) show_gui();
        else if (want == 2 && shown.load()) hide_gui();

        if (request_resize.exchange(false)) {
            // the plugin wants another size: the window follows, the view is told
            const uint32_t w = req_w.load(), h = req_h.load();
            if (w != last_w || h != last_h) {
                last_w = w; last_h = h;
                window->resize((int)w, (int)h);
                v3_view_rect r{0, 0, (int32_t)w, (int32_t)h};
                v3_cpp_obj(view)->on_size(view, &r);
            }
        }
        if (user_resize.exchange(false)) {
            uint32_t w = user_w.load(), h = user_h.load();
            if (w != last_w || h != last_h) {
                if (can_resize) {
                    v3_view_rect r{0, 0, (int32_t)w, (int32_t)h};
                    v3_cpp_obj(view)->check_size_constraint(view, &r);     // the plugin may round it
                    w = (uint32_t)(r.right - r.left);
                    h = (uint32_t)(r.bottom - r.top);
                    const bool adjusted = (w != user_w.load() || h != user_h.load());
                    last_w = w; last_h = h;
                    v3_cpp_obj(view)->on_size(view, &r);
                    if (adjusted) window->resize((int)w, (int)h);
                } else {
                    window->resize((int)last_w, (int)last_h);              // the GUI has a fixed size
                }
            }
        }
    }

    // the run loop of the GUI, in the main thread
    struct Timer { v3_timer_handler** h; uint64_t period_ms; std::chrono::steady_clock::time_point next; };
    struct Fd { v3_event_handler** h; int fd; };

    void service_timers() {
        std::vector<v3_timer_handler**> due;
        {
            std::lock_guard<std::mutex> l(io_mtx);
            const auto now = std::chrono::steady_clock::now();
            for (Timer& t : timers) {
                if (now < t.next) continue;
                t.next = now + std::chrono::milliseconds(t.period_ms);
                v3_cpp_obj_ref(t.h);                     // it stays valid while it is called
                due.push_back(t.h);
            }
        }
        for (auto h : due) {
            v3_cpp_obj(h)->on_timer(h);                  // a timer can end in here: not under the lock
            v3_cpp_obj_unref(h);
        }
    }

    void service_fds() {
        std::vector<pollfd> p;
        std::vector<v3_event_handler**> hs;
        {
            std::lock_guard<std::mutex> l(io_mtx);
            for (const Fd& f : fds) {
                p.push_back({f.fd, POLLIN, 0});
                v3_cpp_obj_ref(f.h);
                hs.push_back(f.h);
            }
        }
        if (!p.empty() && poll(p.data(), p.size(), 0) > 0)
            for (size_t i = 0; i < p.size(); ++i)
                if (p[i].revents & (POLLIN | POLLERR | POLLHUP)) v3_cpp_obj(hs[i])->on_fd_is_set(hs[i], p[i].fd);
        for (auto h : hs) v3_cpp_obj_unref(h);
    }

/****************************************************************
                    PARAMETERS
****************************************************************/

    // The parameters, as controls for HostActions: the id is the port and the symbol
    // (as a number), the value the normalized one. The tables the audio thread reads are
    // made once, like in ClapHost.
    struct Param {
        v3_param_id id = 0;
        std::string name, group, units;
        bool list = false;
        double def = 0;
        bool stepped = false;
        int32_t steps = 0;
        bool automatable = false;
    };

    bool init_params() {
        std::vector<Param> list;
        if (controller) {
            const int32_t n = v3_cpp_obj(controller)->get_parameter_count(controller);
            for (int32_t i = 0; i < n; ++i) {
                v3_param_info info;
                std::memset(&info, 0, sizeof(info));
                if (v3_cpp_obj(controller)->get_parameter_info(controller, i, &info) != V3_OK) continue;
                if (info.flags & (V3_PARAM_IS_HIDDEN | V3_PARAM_READ_ONLY | V3_PARAM_PROGRAM_CHANGE)) continue;
                Param p;
                p.id = info.param_id;
                p.name = utf8(info.title, 128);
                p.units = utf8(info.units, 128);
                p.list = (info.flags & V3_PARAM_IS_LIST) != 0;
                p.def = info.default_normalised_value;
                p.steps = info.step_count;
                p.stepped = info.step_count > 0;
                p.automatable = (info.flags & V3_PARAM_CAN_AUTOMATE) != 0;
                list.push_back(std::move(p));
            }
        }
        std::lock_guard<std::mutex> l(params_mtx);
        param_list = std::move(list);
        const size_t n = param_list.size();
        param_ids.assign(n, 0);
        param_value.reset(new std::atomic<double>[n ? n : 1]);
        param_pending.reset(new std::atomic<double>[n ? n : 1]);
        param_dirty.reset(new std::atomic<bool>[n ? n : 1]);
        ctrl_dirty.reset(new std::atomic<bool>[n ? n : 1]);
        for (size_t i = 0; i < n; ++i) {
            param_ids[i] = param_list[i].id;
            param_index[param_list[i].id] = (uint32_t)i;
            param_value[i].store(param_list[i].def);
            param_pending[i].store(0.0);
            param_dirty[i].store(false);
            ctrl_dirty[i].store(false);
        }
        param_count.store(n, std::memory_order_release);
        read_values_locked();
        return true;
    }

    void read_values_locked() {
        if (!controller) return;
        for (size_t i = 0; i < param_list.size(); ++i)
            param_value[i].store(v3_cpp_obj(controller)->get_parameter_normalised(controller, param_list[i].id));
    }

    void refresh_values() {
        std::lock_guard<std::mutex> l(params_mtx);
        read_values_locked();
    }

    // what the host set: the controller (its GUI) learns it in the main thread
    void push_params_to_controller() {
        if (!controller || !any_ctrl_dirty.exchange(false)) return;
        const size_t n = param_count.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i)
            if (ctrl_dirty[i].exchange(false))
                v3_cpp_obj(controller)->set_parameter_normalised(controller, param_ids[i], param_value[i].load());
    }

    // the user moved a knob in the GUI: the processor gets it with the next block
    void plugin_edited(v3_param_id id, double v) {
        auto it = param_index.find(id);
        if (it == param_index.end()) return;
        param_value[it->second].store(v);
        param_pending[it->second].store(v);
        param_dirty[it->second].store(true);
        any_param_dirty.store(true, std::memory_order_release);
    }

    void add_param_changes() {
        in_params.clear();
        if (!any_param_dirty.exchange(false, std::memory_order_acquire)) return;
        const size_t n = param_count.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i)
            if (param_dirty[i].exchange(false)) in_params.add(param_ids[i], param_pending[i].load());
    }

    void list_controls(std::vector<HostActions::CtrlInfo>& out) {
        std::lock_guard<std::mutex> l(params_mtx);
        for (int pass = 0; pass < 2; ++pass) {
            for (const Param& p : param_list) {
                if (p.automatable != (pass == 0)) continue;
                HostActions::CtrlInfo c;
                c.port = p.id;
                c.symbol = std::to_string(p.id);
                c.name = p.name.empty() ? c.symbol : p.name;
                c.group = p.group;
                c.min = 0.0f;
                c.max = 1.0f;
                c.def = (float)p.def;
                c.stepped = p.stepped;
                c.steps = p.steps > 0 ? (uint32_t)p.steps : 0;
                c.list = p.list;
                out.push_back(std::move(c));
            }
        }
    }

    // the value as the controller shows it, main thread
    std::string param_text(uint32_t port, float v) {
        std::string units;
        {
            std::lock_guard<std::mutex> l(params_mtx);
            auto it = param_index.find(port);
            if (it == param_index.end()) return std::string();
            units = param_list[it->second].units;
        }
        v3_str_128 s{};
        if (!controller || v3_cpp_obj(controller)->get_parameter_string_for_value(controller, port, v, s) != V3_OK)
            return std::string();
        std::string r = utf8(s, 128);
        if (!r.empty() && !units.empty()) r += " " + units;
        return r;
    }

    void set_control(uint32_t port, float v) {
        std::lock_guard<std::mutex> l(params_mtx);
        auto it = param_index.find(port);
        if (it == param_index.end()) return;
        const Param& p = param_list[it->second];
        double d = std::min(1.0, std::max(0.0, (double)v));
        if (p.steps > 0) d = std::round(d * p.steps) / p.steps;     // a stepped parameter: a step
        param_value[it->second].store(d);
        param_pending[it->second].store(d);
        param_dirty[it->second].store(true);
        any_param_dirty.store(true, std::memory_order_release);
        ctrl_dirty[it->second].store(true);
        any_ctrl_dirty.store(true, std::memory_order_release);
    }

    float get_control(uint32_t port) {
        std::lock_guard<std::mutex> l(params_mtx);
        auto it = param_index.find(port);
        return it == param_index.end() ? 0.0f : (float)param_value[it->second].load();
    }

/****************************************************************
                    PROCESS
****************************************************************/

    static void process_wrapper(uint32_t nframes, void* userdata) {
        static_cast<Vst3Host*>(userdata)->process(nframes);
    }

    void add_event(const v3_event& e) {
        if (in_events.count < EventList::MAX) in_events.ev[(size_t)in_events.count++] = e;
    }

    // the MIDI of the engine as VST3 events; controllers go to parameters through the MIDI mapping
    void read_midi_input(uint32_t nframes) {
        in_events.count = 0;
        midi_learn.read(ctrl_in, nframes);
        if (!midi_in) return;
        IMidiBuffer* mb = midi_in->midi_buffer(nframes);
        const uint32_t n = mb->event_count();
        for (uint32_t i = 0; i < n; ++i) {
            DspMidiEvent m;
            if (!mb->get_event(i, m) || m.size == 0 || m.size > 3) continue;
            if (midi_learn.midi(m.data, m.size)) continue;   // ours, not the plugin's
            const uint8_t st = m.data[0] & 0xF0;
            const int16_t ch = (int16_t)(m.data[0] & 0x0F);
            const uint8_t d1 = m.size > 1 ? m.data[1] : 0, d2 = m.size > 2 ? m.data[2] : 0;
            v3_event e;
            std::memset(&e, 0, sizeof(e));
            e.sample_offset = (int32_t)std::min(m.frame, nframes - 1);
            e.flags = V3_EVENT_IS_LIVE;
            if (st == 0x90 && d2 > 0) {
                e.type = V3_EVENT_NOTE_ON;
                e.note_on.channel = ch; e.note_on.pitch = d1; e.note_on.velocity = d2 / 127.0f; e.note_on.note_id = -1;
                add_event(e);
            } else if (st == 0x80 || st == 0x90) {
                e.type = V3_EVENT_NOTE_OFF;
                e.note_off.channel = ch; e.note_off.pitch = d1; e.note_off.velocity = d2 / 127.0f; e.note_off.note_id = -1;
                add_event(e);
            } else if (st == 0xA0) {
                e.type = V3_EVENT_POLY_PRESSURE;
                e.poly_pressure.channel = ch; e.poly_pressure.pitch = d1;
                e.poly_pressure.pressure = d2 / 127.0f; e.poly_pressure.note_id = -1;
                add_event(e);
            } else if (midi_map && (st == 0xB0 || st == 0xD0 || st == 0xE0)) {
                // CC (0..127), channel pressure (128), pitch bend (129): a parameter, if the plugin maps it
                int16_t cc = st == 0xB0 ? d1 : st == 0xD0 ? 128 : 129;
                double v = st == 0xB0 ? d2 / 127.0 : st == 0xD0 ? d1 / 127.0 : ((d2 << 7) | d1) / 16383.0;
                v3_param_id id = 0;
                if (v3_cpp_obj(midi_map)->get_midi_controller_assignment(midi_map, 0, ch, cc, &id) == V3_OK) {
                    in_params.add(id, v, e.sample_offset);
                    // the value is the one of the parameter now, and the controller (its GUI) is told in runUi()
                    auto it = param_index.find(id);
                    if (it != param_index.end()) {
                        param_value[it->second].store(v);
                        ctrl_dirty[it->second].store(true);
                        any_ctrl_dirty.store(true, std::memory_order_release);
                    }
                }
            }
        }
    }

    // what the plugin says back: notes to the MIDI out, knobs to the values
    void write_outputs(uint32_t nframes) {
        for (int i = 0; i < out_params.count; ++i) {
            ParamQueue& q = out_params.q[(size_t)i];
            if (!q.count) continue;
            auto it = param_index.find(q.id);
            if (it != param_index.end()) param_value[it->second].store(q.value[q.count - 1]);
        }
        if (!midi_out) return;
        IMidiBuffer* mb = midi_out->midi_buffer(nframes);
        mb->clear();
        for (int i = 0; i < out_events.count; ++i) {
            const v3_event& e = out_events.ev[(size_t)i];
            uint8_t d[3];
            if (e.type == V3_EVENT_NOTE_ON) {
                d[0] = (uint8_t)(0x90 | (e.note_on.channel & 0x0F)); d[1] = (uint8_t)(e.note_on.pitch & 0x7F);
                d[2] = (uint8_t)std::min(127.0f, std::max(1.0f, e.note_on.velocity * 127.0f));
            } else if (e.type == V3_EVENT_NOTE_OFF) {
                d[0] = (uint8_t)(0x80 | (e.note_off.channel & 0x0F)); d[1] = (uint8_t)(e.note_off.pitch & 0x7F);
                d[2] = (uint8_t)std::min(127.0f, std::max(0.0f, e.note_off.velocity * 127.0f));
            } else if (e.type == V3_EVENT_POLY_PRESSURE) {
                d[0] = (uint8_t)(0xA0 | (e.poly_pressure.channel & 0x0F)); d[1] = (uint8_t)(e.poly_pressure.pitch & 0x7F);
                d[2] = (uint8_t)std::min(127.0f, std::max(0.0f, e.poly_pressure.pressure * 127.0f));
            } else if (e.type == V3_EVENT_LEGACY_MIDI_CC_OUT) {
                d[0] = (uint8_t)(0xB0 | (e.midi_cc_out.channel & 0x0F)); d[1] = e.midi_cc_out.cc_number & 0x7F;
                d[2] = (uint8_t)e.midi_cc_out.value;
            } else {
                continue;
            }
            mb->write_event((uint32_t)std::min<int32_t>(std::max<int32_t>(0, e.sample_offset), (int32_t)nframes - 1), d, 3);
        }
    }

    bool aliases_output(const float* b) const {
        for (const auto& o : out_ptrs)
            for (const float* p : o)
                if (p == b) return true;
        return false;
    }

    void silence_outputs(uint32_t nframes) {
        for (const auto& o : out_ptrs)
            for (float* p : o)
                if (p) std::memset(p, 0, nframes * sizeof(float));
    }

    void process(uint32_t nframes) {
        if (shutdown.load(std::memory_order_acquire) || !processor) return;
        if (!processing) {
            v3_cpp_obj(processor)->set_processing(processor, true);   // a plugin may refuse: it still runs
            processing = true;
        }
        for (size_t i = 0; i < audio_out.size(); ++i)
            for (size_t c = 0; c < audio_out[i].chans.size(); ++c)
                out_ptrs[i][c] = audio_out[i].chans[c]->audio_buffer(nframes);
        if (nframes > max_frames) {            // a block larger than the plugin was told: silence
            silence_outputs(nframes);
            return;
        }
        size_t s = 0;
        for (size_t i = 0; i < audio_in.size(); ++i) {
            for (size_t c = 0; c < audio_in[i].chans.size(); ++c, ++s) {
                float* b = audio_in[i].chans[c]->audio_buffer(nframes);
                if (aliases_output(b)) {       // the plugin does not get input and output in the same memory
                    std::memcpy(scratch[s].data(), b, nframes * sizeof(float));
                    b = scratch[s].data();
                }
                in_ptrs[i][c] = b;
            }
            in_bufs[i].channel_silence_bitset = 0;
        }
        silence_outputs(nframes);
        for (auto& b : out_bufs) b.channel_silence_bitset = 0;

        add_param_changes();
        read_midi_input(nframes);
        out_events.count = 0;
        out_params.clear();

        v3_process_data pd;
        std::memset(&pd, 0, sizeof(pd));
        pd.process_mode = V3_REALTIME;
        pd.symbolic_sample_size = V3_SAMPLE_32;
        pd.nframes = (int32_t)nframes;
        pd.num_input_buses = (int32_t)in_bufs.size();
        pd.num_output_buses = (int32_t)out_bufs.size();
        pd.inputs = in_bufs.empty() ? nullptr : in_bufs.data();
        pd.outputs = out_bufs.empty() ? nullptr : out_bufs.data();
        pd.input_params = reinterpret_cast<v3_param_changes**>(in_params.iface());
        pd.output_params = reinterpret_cast<v3_param_changes**>(out_params.iface());
        pd.input_events = reinterpret_cast<v3_event_list**>(in_events.iface());
        pd.output_events = reinterpret_cast<v3_event_list**>(out_events.iface());
        const HostTransport t = engine->transport();
        proc_ctx.state = V3_PROCESS_CTX_TEMPO_VALID | V3_PROCESS_CTX_TIME_SIG_VALID |
                         V3_PROCESS_CTX_PROJECT_TIME_VALID;
        if (t.playing) proc_ctx.state |= V3_PROCESS_CTX_PLAYING;
        if (t.has_position) proc_ctx.state |= V3_PROCESS_CTX_BAR_POSITION_VALID;
        proc_ctx.bpm = t.tempo;
        proc_ctx.time_sig_numerator = t.numerator;
        proc_ctx.time_sig_denom = t.denominator;
        proc_ctx.project_time_quarters = t.position;
        proc_ctx.bar_position_quarters = t.bar_start();
        proc_ctx.project_time_in_samples = t.has_position ? t.frame : (int64_t)sample_pos;
        proc_ctx.continuous_time_in_samples = (int64_t)sample_pos;
        pd.ctx = &proc_ctx;
        const v3_result r = v3_cpp_obj(processor)->process(processor, &pd);
        sample_pos += nframes;
        if (r != V3_OK) { silence_outputs(nframes); return; }
        write_outputs(nframes);
    }

/****************************************************************
                    HOST ACTIONS (patchbay, session)
****************************************************************/

    void register_host_actions() {
        std::string n = engine ? engine->instance_name() : std::string();
        if (n.empty()) return;
        action_name = n;
        HostActions::Entry e;
        e.toggle_ui = [this]() { want_visible.store(shown.load() ? 2 : 1); };
        e.show_ui = [this](bool v) { want_visible.store(v ? 1 : 2); };
        e.ui_state = [this]() { return has_gui.load() ? (shown.load() ? 1 : 0) : -1; };
        e.ui_geometry = [this](int& x, int& y, int& w, int& h) {
            UiGeometry g;                     // not under main_mtx: closeHost() waits for this call
            if (!window || !window->get_geometry(g)) return false;
            x = g.x; y = g.y; w = g.w; h = g.h;
            return true;
        };
        e.close_host = [this]() { request_shutdown(); };
        e.uri = plugin_id;
        e.format = "vst3";
        e.path = plugin_path;
        e.list_controls = [this](std::vector<HostActions::CtrlInfo>& out) { list_controls(out); };
        e.set_control = [this](uint32_t port, float v) { set_control(port, v); };
        e.get_control = [this](uint32_t port) { return get_control(port); };
        e.layout = current_layout;
        e.layouts = layouts;
        e.save_state = [this](const std::string& dir) { return save_state(dir); };
        e.restore_state = [this](const std::string& dir) { return restore_state(dir); };
        actions_->add(action_name, std::move(e));
    }

    void unregister_host_actions() {
        if (action_name.empty()) return;
        actions_->remove(action_name);   // waits for a running call
        action_name.clear();
    }

    std::unique_ptr<IDspEngine> engine;
    HostActions* actions_ = &HostActions::global();

    // the plugin
    void* lib = nullptr;
    bool (*module_exit)() = nullptr;
    v3_plugin_factory** factory = nullptr;
    v3_component** component = nullptr;
    v3_audio_processor** processor = nullptr;
    v3_edit_controller** controller = nullptr;
    v3_connection_point** comp_point = nullptr;
    v3_connection_point** ctrl_point = nullptr;
    Vst3ConnectionProxy proxy;
    v3_midi_mapping** midi_map = nullptr;
    bool controller_separate = false;
    v3_tuid class_id{};
    std::string plugin_id, plugin_name, plugin_path, action_name;
    uint32_t sample_rate = 48000;
    uint32_t max_frames = MAX_BLOCK_LENGTH;
    bool active = false;
    bool processing = false;

    // the buses and ports
    std::string wanted_layout, current_layout;
    std::vector<std::string> layouts;
    std::vector<AudioBus> audio_in, audio_out;
    bool has_event_in = false, has_event_out = false;
    std::unique_ptr<IDspPort> midi_in_port, midi_out_port;
    IMidiPort* midi_in = nullptr;
    IMidiPort* midi_out = nullptr;
    std::vector<v3_audio_bus_buffers> in_bufs, out_bufs;
    std::vector<std::vector<float*>> in_ptrs, out_ptrs;
    std::vector<std::vector<float>> scratch;

    // the objects of the host
    HostApp host_app;
    Handler handler;
    Handler2 handler2;
    Frame frame;
    RunLoop run_loop;
    EventList in_events, out_events;
    ParamChanges in_params, out_params;
    v3_process_context proc_ctx;
    uint64_t sample_pos = 0;

    // the parameters; the tables the audio thread reads are made once
    std::mutex params_mtx;
    std::vector<Param> param_list;
    std::vector<v3_param_id> param_ids;
    std::unordered_map<v3_param_id, uint32_t> param_index;
    std::unique_ptr<std::atomic<double>[]> param_value;     // the value now (normalized)
    std::unique_ptr<std::atomic<double>[]> param_pending;   // what was set, for the next block
    std::unique_ptr<std::atomic<bool>[]> param_dirty;
    std::unique_ptr<std::atomic<bool>[]> ctrl_dirty;        // the controller has to be told
    std::atomic<bool> any_param_dirty{false};
    std::atomic<bool> any_ctrl_dirty{false};
    std::atomic<size_t> param_count{0};

    std::recursive_mutex main_mtx;          // the calls into the plugin of the main thread
    std::atomic<bool> run{false};
    std::atomic<bool> is_down{false};
    std::atomic<bool> closed{false};
    std::atomic<bool> shutdown{false};
    std::atomic<bool> shutdown_requested{false};
    std::atomic<bool> latency_changed{false};
    std::atomic<bool> values_changed{false};

    // the GUI
    std::function<std::unique_ptr<IHostWindow>()> window_factory;
    std::unique_ptr<IHostWindow> window;
    v3_plugin_view** view = nullptr;
    bool can_resize = false;
    uint32_t last_w = 0, last_h = 0;        // the size the plugin and the window agree on
    bool start_hidden = false;
    bool exit_on_close = false;
    bool has_start_geo = false;
    struct { int x = 0, y = 0, w = 0, h = 0; } start_geo;
    std::atomic<bool> has_gui{false};
    ParamWindowFactory param_window_factory;
    MidiLearn midi_learn;
    std::unique_ptr<IDspPort> ctrl_port;     // MIDI learn of a plugin without MIDI input
    IMidiPort* ctrl_in = nullptr;
    bool generic = false;                   // window is our editor
    std::atomic<bool> shown{false};
    std::atomic<int> want_visible{0};       // 1 show, 2 hide
    std::atomic<bool> user_hidden{false};
    std::atomic<bool> request_resize{false}, user_resize{false};
    std::atomic<uint32_t> req_w{0}, req_h{0}, user_w{0}, user_h{0};
    std::mutex io_mtx;                      // the timers and file descriptors of the run loop
    std::vector<Timer> timers;
    std::vector<Fd> fds;
};

// the handler tells that it is also a handler2
inline v3_result V3_API Vst3Host::Handler::qi(void* self, const v3_tuid iid, void** obj) {
    Handler* h = object<Handler>(self);
    if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_component_handler_iid)) {
        *obj = self;
        return V3_OK;
    }
    if (v3_tuid_match(iid, v3_component_handler2_iid)) {
        *obj = h->host->handler2.iface();
        return V3_OK;
    }
    *obj = nullptr;
    return V3_NO_INTERFACE;
}
