
/*
 * LadspaHost.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "IDspEngine.hpp"
#include "IPluginInstance.hpp"
#include "HostActions.hpp"
#include "DummyEngine.hpp"
#include "LadspaScanner.hpp"
#include "IHostWindow.hpp"
#include "ParamModel.hpp"

/****************************************************************
    LadspaHost - run a LADSPA plugin

    The control inputs are the parameters, their ranges and
    defaults come from the port range hints. LADSPA plugins have
    no GUI, the editor is the parameter window, and no state, the
    values of the controls are all there is to save.
****************************************************************/

class LadspaHost : public IPluginInstance {
public:
    using MainThreadRunner = std::function<bool(std::function<bool()>)>;

    LadspaHost() { engine = std::make_unique<DummyEngine>(); }
    ~LadspaHost() { closeHost(); }

    LadspaHost(const LadspaHost&) = delete;
    LadspaHost& operator=(const LadspaHost&) = delete;

    PluginFormat format() const override { return PluginFormat::LADSPA; }
    void set_engine(std::unique_ptr<IDspEngine> e) override { engine = std::move(e); }
    void setHostActions(HostActions* a) override { actions_ = a ? a : &HostActions::global(); }
    void set_main_thread_runner(MainThreadRunner r) { runner_ = std::move(r); }
    // the parameter window, set before initUi()
    void set_param_window_factory(ParamWindowFactory f) { param_window_factory = std::move(f); }

    void setStartHidden(bool hidden) override { start_hidden = hidden; }
    void setStartGeometry(int x, int y, int w, int h) override {
        start_geo.x = x; start_geo.y = y; start_geo.w = w; start_geo.h = h;
        has_start_geo = true;
    }
    void set_exit_on_close(bool v) override { exit_on_close = v; }
    bool is_nogui() override { return !has_gui.load(); }

    bool load(const PluginRef& ref) override {
        if (ref.format != PluginFormat::LADSPA || ref.id.empty()) return false;
        plugin_id = ref.id;
        const bool ok = open_plugin(ref) && init_engine() && init_ports() && instantiate();
        if (!ok) { closeHost(); return false; }
        init_midi_learn();
        return true;
    }

    bool initUi() override {
        init_param_window();
        register_host_actions();
        return engine->activate();
    }

    void setRun() override { run.store(true, std::memory_order_release); }
    bool getRun() override { return run.load(); }
    bool isDown() override { return is_down.load(); }
    std::string getInstanceName() const override { return engine ? engine->instance_name() : std::string(); }

    void runUi() override {
        if (!run.load()) return;
        if (shutdown_requested.load()) {
            shutdown.store(true, std::memory_order_release);
            run.store(false, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            closeHost();
            return;
        }
        if (!handle) return;
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        midi_learn.poll([this](uint32_t port, float v) { set_control(port, v); });
        service_gui();
    }

    void request_shutdown() override { shutdown_requested.store(true, std::memory_order_release); }

    void closeHost() override {
        if (closed.exchange(true)) return;
        alive_->store(false);
        shutdown.store(true, std::memory_order_release);
        unregister_host_actions();
        engine->deactivate();                  // no process() runs after this
        close_gui();
        destroy_plugin();
        engine->close();
        audio_in.clear();
        audio_out.clear();
        ctrl_port.reset();
        ctrl_in = nullptr;
        is_down.store(true);
    }

    // one file in dir: "port value" per control
    bool save_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec || !handle) return false;
        midi_learn.save(dir);
        std::ofstream f(fs::path(dir) / "state.ladspa", std::ios::trunc);
        f.imbue(std::locale::classic());
        f.precision(9);
        for (const Param& p : params) f << p.port << ' ' << value[p.port].load() << '\n';
        return (bool)f;
    }

    bool restore_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        midi_learn.load(dir);
        std::ifstream f(std::filesystem::path(dir) / "state.ladspa");
        if (!handle || !f) return true;
        f.imbue(std::locale::classic());
        uint32_t port = 0;
        float v = 0;
        while (f >> port >> v) set_control(port, v);
        return true;
    }

private:
    struct Port { std::unique_ptr<IDspPort> port; IAudioPort* audio; uint32_t index; };
    // a control input, fixed after load()
    struct Param {
        uint32_t port;
        std::string name;
        float min, max, def;
        bool integer, toggled, log;
    };

    bool open_plugin(const PluginRef& ref) {
        namespace fs = std::filesystem;
        const size_t sep = ref.id.find(".so:");
        if (sep == std::string::npos) return false;
        const std::string file = ref.id.substr(0, sep + 3), label = ref.id.substr(sep + 4);
        std::error_code ec;
        plugin_path = ref.path;
        if (plugin_path.empty() || !fs::is_regular_file(plugin_path, ec)) {
            plugin_path.clear();
            for (const std::string& f : LadspaScanner::find_files())
                if (LadspaScanner::file_of(f) == file) { plugin_path = f; break; }
        }
        if (plugin_path.find('/') == std::string::npos ||
                !(lib = dlopen(plugin_path.c_str(), RTLD_NOW | RTLD_LOCAL))) {
            fprintf(stderr, "LadspaHost: can not load \"%s\"\n", ref.id.c_str());
            return false;
        }
        auto fn = reinterpret_cast<LADSPA_Descriptor_Function>(dlsym(lib, "ladspa_descriptor"));
        for (unsigned long i = 0; fn; ++i) {
            const LADSPA_Descriptor* d = fn(i);
            if (!d) break;
            if (d->Label && label == d->Label) { descriptor = d; break; }
        }
        if (!descriptor || !descriptor->instantiate || !descriptor->connect_port || !descriptor->run) {
            fprintf(stderr, "LadspaHost: no plugin \"%s\"\n", ref.id.c_str());
            return false;
        }
        return true;
    }

    bool init_engine() {
        plugin_name = descriptor->Name && *descriptor->Name ? descriptor->Name : descriptor->Label;
        // ':' splits a JACK port name from the client name, '/' is a path
        for (char& c : plugin_name)
            if (c == ':' || c == '/') c = '-';
        if (plugin_name.size() > 48) {
            size_t len = 48;
            while (len > 1 && ((unsigned char)plugin_name[len] & 0xC0) == 0x80) --len;  // keep utf-8 whole
            plugin_name.resize(len);
        }
        if (!engine->open(plugin_name)) return false;
        max_frames = std::max<uint32_t>(MAX_BLOCK_LENGTH, engine->buffer_size());
        engine->set_process_callback(&LadspaHost::process_wrapper, this);
        return true;
    }

    static std::string port_name(const char* dir, int i, int n) {
        if (n == 2) return std::string(dir) + (i == 0 ? "_L" : "_R");
        return n == 1 ? std::string(dir) : std::string(dir) + "_" + std::to_string(i + 1);
    }

    bool init_ports() {
        const uint32_t count = (uint32_t)descriptor->PortCount;
        ctrl.assign(count, 0.0f);
        value = std::make_unique<std::atomic<float>[]>(count);
        const float sr = (float)(engine->sample_rate() ? engine->sample_rate() : 48000);
        int n_in = 0, n_out = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const LADSPA_PortDescriptor d = descriptor->PortDescriptors[i];
            if (LADSPA_IS_PORT_AUDIO(d)) ++(LADSPA_IS_PORT_INPUT(d) ? n_in : n_out);
        }
        int in = 0, out = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const LADSPA_PortDescriptor d = descriptor->PortDescriptors[i];
            const std::string name = descriptor->PortNames[i] ? descriptor->PortNames[i] : "";
            const bool input = LADSPA_IS_PORT_INPUT(d);
            if (LADSPA_IS_PORT_AUDIO(d)) {
                auto port = engine->create_audio_port(
                        input ? port_name("in", in++, n_in) : port_name("out", out++, n_out), input);
                auto* a = dynamic_cast<IAudioPort*>(port.get());
                if (!a) return false;
                (input ? audio_in : audio_out).push_back({std::move(port), a, i});
            } else if (input) {
                Param p = param_of(i, name, sr);
                ctrl[i] = p.def;
                value[i].store(p.def);
                params.push_back(std::move(p));
            } else if (name == "latency" || name == "_latency") {
                latency_port = (int)i;
            }
        }
        return true;
    }

    // range and default from the port range hints
    Param param_of(uint32_t port, const std::string& name, float sr) const {
        const LADSPA_PortRangeHint& h = descriptor->PortRangeHints[port];
        const LADSPA_PortRangeHintDescriptor d = h.HintDescriptor;
        Param p{port, name.empty() ? "Port " + std::to_string(port) : name, 0, 1, 0,
                LADSPA_IS_HINT_INTEGER(d) != 0, LADSPA_IS_HINT_TOGGLED(d) != 0, false};
        const bool below = LADSPA_IS_HINT_BOUNDED_BELOW(d), above = LADSPA_IS_HINT_BOUNDED_ABOVE(d);
        const float scale = LADSPA_IS_HINT_SAMPLE_RATE(d) ? sr : 1.0f;
        float lo = below ? h.LowerBound * scale : 0.0f;
        float hi = above ? h.UpperBound * scale : 0.0f;
        if (!above) hi = std::max(1.0f, lo * 4.0f);        // make up a range
        if (!below) lo = std::min(0.0f, hi - 1.0f);
        if (lo > hi) std::swap(lo, hi);

        const bool logarithmic = LADSPA_IS_HINT_LOGARITHMIC(d) && lo > 0 && hi > 0;
        auto between = [&](float t) {
            return logarithmic ? std::exp(std::log(lo) * (1 - t) + std::log(hi) * t)
                               : lo * (1 - t) + hi * t;
        };
        float def = lo > 0 || hi < 0 ? lo : 0.0f;          // without a default hint
        bool fixed = false;                                // a default which is a number
        if (LADSPA_IS_HINT_DEFAULT_MINIMUM(d)) def = lo;
        else if (LADSPA_IS_HINT_DEFAULT_LOW(d)) def = between(0.25f);
        else if (LADSPA_IS_HINT_DEFAULT_MIDDLE(d)) def = between(0.5f);
        else if (LADSPA_IS_HINT_DEFAULT_HIGH(d)) def = between(0.75f);
        else if (LADSPA_IS_HINT_DEFAULT_MAXIMUM(d)) def = hi;
        else if (LADSPA_IS_HINT_DEFAULT_0(d)) { def = 0; fixed = true; }
        else if (LADSPA_IS_HINT_DEFAULT_1(d)) { def = 1; fixed = true; }
        else if (LADSPA_IS_HINT_DEFAULT_100(d)) { def = 100; fixed = true; }
        else if (LADSPA_IS_HINT_DEFAULT_440(d)) { def = 440; fixed = true; }
        if (fixed) {                                       // widen a range we made up
            if (!above) hi = std::max(hi, def * 2.0f);
            if (!below) lo = std::min(lo, def);
        }
        if (p.toggled) { lo = 0; hi = 1; def = def > 0 ? 1.0f : 0.0f; }
        def = std::min(hi, std::max(lo, def));
        if (p.integer) def = std::round(def);
        p.min = lo;
        p.max = hi;
        p.def = def;
        p.log = LADSPA_IS_HINT_LOGARITHMIC(d) && lo > 0 && !p.integer;
        return p;
    }

    bool instantiate() {
        const unsigned long sr = engine->sample_rate() ? engine->sample_rate() : 48000;
        handle = descriptor->instantiate(descriptor, sr);
        if (!handle) {
            fprintf(stderr, "LadspaHost: can not instantiate \"%s\"\n", plugin_id.c_str());
            return false;
        }
        for (uint32_t i = 0; i < ctrl.size(); ++i)
            if (LADSPA_IS_PORT_CONTROL(descriptor->PortDescriptors[i]))
                descriptor->connect_port(handle, i, &ctrl[i]);
        // every port has to be connected before activate()
        silent.assign(max_frames, 0.0f);
        inplace_broken = LADSPA_IS_INPLACE_BROKEN(descriptor->Properties);
        if (inplace_broken) scratch.assign(audio_in.size(), std::vector<float>(max_frames, 0.0f));
        for (const Port& p : audio_in) descriptor->connect_port(handle, p.index, silent.data());
        for (const Port& p : audio_out) descriptor->connect_port(handle, p.index, silent.data());
        if (descriptor->activate) descriptor->activate(handle);
        return true;
    }

    void destroy_plugin() {
        if (handle) {
            if (descriptor->deactivate) descriptor->deactivate(handle);
            if (descriptor->cleanup) descriptor->cleanup(handle);
            handle = nullptr;
        }
        descriptor = nullptr;
        if (lib) { dlclose(lib); lib = nullptr; }
    }

    static void process_wrapper(uint32_t nframes, void* userdata) {
        static_cast<LadspaHost*>(userdata)->process(nframes);
    }

    void process(uint32_t nframes) {
        if (shutdown.load(std::memory_order_acquire) || !handle) return;
        if (nframes > max_frames) {
            for (auto& o : audio_out) std::memset(o.audio->audio_buffer(nframes), 0, nframes * sizeof(float));
            return;
        }
        midi_learn.read(ctrl_in, nframes);
        if (ctrl_in) {
            IMidiBuffer* mb = ctrl_in->midi_buffer(nframes);
            const uint32_t n = mb->event_count();
            for (uint32_t i = 0; i < n; ++i) {
                DspMidiEvent ev;
                if (mb->get_event(i, ev) && ev.size) midi_learn.midi(ev.data, ev.size);
            }
        }
        for (const Param& p : params) ctrl[p.port] = value[p.port].load(std::memory_order_relaxed);

        for (size_t i = 0; i < audio_in.size(); ++i) {
            float* b = audio_in[i].audio->audio_buffer(nframes);
            if (inplace_broken) {
                std::memcpy(scratch[i].data(), b, nframes * sizeof(float));
                b = scratch[i].data();
            }
            descriptor->connect_port(handle, audio_in[i].index, b);
        }
        for (const Port& p : audio_out)
            descriptor->connect_port(handle, p.index, p.audio->audio_buffer(nframes));
        descriptor->run(handle, nframes);

        if (latency_port >= 0) {
            const uint32_t lat = (uint32_t)std::max(0.0f, ctrl[latency_port]);
            if (lat != latency) { latency = lat; engine->set_latency(lat); }
        }
    }

    HostActions::CtrlInfo ctrl_info(const Param& p) const {
        HostActions::CtrlInfo c;
        c.port = p.port;
        c.symbol = "port" + std::to_string(p.port);
        c.name = p.name;
        c.min = p.min;
        c.max = p.max;
        c.def = p.def;
        if (p.toggled) { c.stepped = true; c.steps = 1; }
        else if (p.integer && p.max - p.min >= 1 && p.max - p.min <= 200) {
            c.stepped = true;
            c.steps = (uint32_t)std::lround(p.max - p.min);
        }
        c.log = p.log && !c.stepped;
        return c;
    }

    void list_controls(std::vector<HostActions::CtrlInfo>& out) {
        for (const Param& p : params) out.push_back(ctrl_info(p));
    }

    const Param* find_param(uint32_t port) const {
        for (const Param& p : params)
            if (p.port == port) return &p;
        return nullptr;
    }

    std::string param_text(uint32_t port, float v) {
        const Param* p = find_param(port);
        if (!p) return {};
        if (p->toggled) return v > 0 ? "On" : "Off";
        const float a = std::fabs(v);
        char buf[32];
        snprintf(buf, sizeof(buf), "%.*f", p->integer || a >= 1000 ? 0 : a >= 100 ? 1 : a >= 1 ? 2 : 3, v);
        return buf;
    }

    void set_control(uint32_t port, float v) {
        const Param* p = find_param(port);
        if (!p || !std::isfinite(v)) return;
        v = std::min(p->max, std::max(p->min, v));
        if (p->toggled) v = v > 0.5f ? 1.0f : 0.0f;
        else if (p->integer) v = std::round(v);
        value[port].store(v, std::memory_order_relaxed);
    }

    float get_control(uint32_t port) {
        return find_param(port) ? value[port].load(std::memory_order_relaxed) : 0.0f;
    }

    // LADSPA has no MIDI, the port is for MIDI learn
    void init_midi_learn() {
        std::vector<HostActions::CtrlInfo> list;
        list_controls(list);
        midi_learn.set_params(list);
        if (list.empty()) return;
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

    void init_param_window() {
        if (!param_window_factory) return;
        ParamModel m = param_model();
        if (m.params.empty()) return;
        window = param_window_factory(std::move(m));
        if (!window) return;
        const int h = window->preferred_height() > 0 ? window->preferred_height() : 600;
        if (!window->create(560, h, plugin_name)) { window.reset(); return; }
        window->set_hidden_callback([this]() { if (shown.load()) user_hidden.store(true); });
        if (has_start_geo) {
            UiGeometry g;
            g.x = start_geo.x; g.y = start_geo.y; g.w = start_geo.w; g.h = start_geo.h;
            window->set_start_geometry(g);
        }
        has_gui.store(true);
        if (!start_hidden) show_gui();
    }

    void show_gui() {
        if (!window) return;
        window->set_transient_for(actions_->owner());
        window->show();
        shown.store(true);
    }

    void hide_gui() {
        shown.store(false);
        if (window) window->hide();
    }

    void close_gui() {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        has_gui.store(false);
        hide_gui();
        if (window) { window->destroy(); window.reset(); }
    }

    void service_gui() {
        if (!window) return;
        window->pump();
        if (user_hidden.exchange(false) && shown.load()) {
            hide_gui();
            if (exit_on_close) request_shutdown();
        }
        const int want = want_visible.exchange(0);
        if (want == 1 && !shown.load()) show_gui();
        else if (want == 2 && shown.load()) hide_gui();
    }

    void register_host_actions() {
        const std::string n = engine ? engine->instance_name() : std::string();
        if (n.empty()) return;
        action_name = n;
        HostActions::Entry e;
        e.toggle_ui = [this]() { want_visible.store(shown.load() ? 2 : 1); };
        e.show_ui = [this](bool v) { want_visible.store(v ? 1 : 2); };
        e.ui_state = [this]() { return has_gui.load() ? (shown.load() ? 1 : 0) : -1; };
        e.ui_geometry = [this](int& x, int& y, int& w, int& h) {
            UiGeometry g;
            if (!window || !window->get_geometry(g)) return false;
            x = g.x; y = g.y; w = g.w; h = g.h;
            return true;
        };
        e.close_host = [this]() { request_shutdown(); };
        e.uri = plugin_id;
        e.format = "ladspa";
        e.path = plugin_path;
        e.list_controls = [this](std::vector<HostActions::CtrlInfo>& out) { list_controls(out); };
        e.set_control = [this](uint32_t port, float v) { set_control(port, v); };
        e.get_control = [this](uint32_t port) { return get_control(port); };
        e.state_unlocked = true;
        e.save_state = [this, run_in = runner_, alive = alive_](const std::string& dir) {
            auto f = [this, alive, dir]() { return alive->load() && save_state(dir); };
            return run_in ? run_in(f) : f();
        };
        e.restore_state = [this, run_in = runner_, alive = alive_](const std::string& dir) {
            auto f = [this, alive, dir]() { return alive->load() && restore_state(dir); };
            return run_in ? run_in(f) : f();
        };
        actions_->add(action_name, std::move(e));
    }

    void unregister_host_actions() {
        if (action_name.empty()) return;
        actions_->remove(action_name);
        action_name.clear();
    }

    std::unique_ptr<IDspEngine> engine;
    HostActions* actions_ = &HostActions::global();
    void* lib = nullptr;
    const LADSPA_Descriptor* descriptor = nullptr;
    LADSPA_Handle handle = nullptr;
    std::string plugin_id, plugin_name, plugin_path, action_name;
    uint32_t max_frames = MAX_BLOCK_LENGTH, latency = 0;
    int latency_port = -1;
    bool inplace_broken = false;

    std::vector<Port> audio_in, audio_out;
    std::unique_ptr<IDspPort> ctrl_port;
    IMidiPort* ctrl_in = nullptr;

    std::vector<Param> params;
    std::vector<float> ctrl;                      // what the control ports are connected to
    std::unique_ptr<std::atomic<float>[]> value;  // the control inputs, any thread
    std::vector<float> silent;
    std::vector<std::vector<float>> scratch;

    std::unique_ptr<IHostWindow> window;
    MainThreadRunner runner_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::recursive_mutex main_mtx;
    bool start_hidden = false, exit_on_close = false, has_start_geo = false;
    struct { int x = 0, y = 0, w = 0, h = 0; } start_geo;
    std::atomic<bool> run{false}, is_down{false}, closed{false}, shutdown{false}, shutdown_requested{false};
    std::atomic<bool> has_gui{false}, shown{false}, user_hidden{false};
    std::atomic<int> want_visible{0};
    ParamWindowFactory param_window_factory;
    MidiLearn midi_learn;
};
