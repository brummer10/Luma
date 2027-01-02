
/*
 * JsfxHost.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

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

#include <ysfx.h>

#include "IDspEngine.hpp"
#include "IPluginInstance.hpp"
#include "HostActions.hpp"
#include "DummyEngine.hpp"
#include "JsfxScanner.hpp"
#include "IHostWindow.hpp"
#include "ParamModel.hpp"
#ifndef NOGUI
#include "JsfxGfxViewX11.hpp"
#endif

/****************************************************************
    JsfxHost - run a JSFX effect with ysfx.

    The sliders are the parameters, the port is the slider index.
    An effect with @gfx gets it in a window of the window factory
    (a JsfxGfxView), with the parameter window beside it. Others, and
    all without a window factory, get the parameter window only.

    The VM of an effect is not thread safe: the audio thread holds
    process_mtx_ while it runs (and is silent when it can't get it),
    saving and restoring the state take it too.
****************************************************************/

class JsfxHost : public IPluginInstance {
public:
    using MainThreadRunner = std::function<bool(std::function<bool()>)>;

    JsfxHost() { engine = std::make_unique<DummyEngine>(); }
    ~JsfxHost() { closeHost(); }

    JsfxHost(const JsfxHost&) = delete;
    JsfxHost& operator=(const JsfxHost&) = delete;

    PluginFormat format() const override { return PluginFormat::JSFX; }
    void set_engine(std::unique_ptr<IDspEngine> e) override { engine = std::move(e); }
    void setHostActions(HostActions* a) override { actions_ = a ? a : &HostActions::global(); }
    void set_main_thread_runner(MainThreadRunner r) { runner_ = std::move(r); }
    // the window for @gfx, set before load()
    void set_window_factory(std::function<std::unique_ptr<IHostWindow>()> f) { window_factory = std::move(f); }
#ifndef NOGUI
    // another view for @gfx than the X11 one, set before initUi()
    void set_view_factory(std::function<std::unique_ptr<JsfxGfxView>()> f) { view_factory = std::move(f); }
#endif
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
        if (ref.format != PluginFormat::JSFX || ref.id.empty()) return false;
        plugin_id = ref.id;
        const bool ok = open_effect(ref) && init_engine() && init_ports();
        if (!ok) { closeHost(); return false; }
        init_params();
        activate_effect();
        init_midi_learn();
        return true;
    }

    bool initUi() override {
        init_gfx_window();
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
        if (!fx) return;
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
        fx.reset();
        engine->close();
        audio_in.clear();
        audio_out.clear();
        midi_in_port.reset();
        midi_out_port.reset();
        ctrl_port.reset();
        midi_in = midi_out = ctrl_in = nullptr;
        is_down.store(true);
    }

    // one file in dir: the sliders and what @serialize writes
    bool save_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec || !fx) return false;
        midi_learn.save(dir);
        ysfx_state_u st;
        {
            std::lock_guard<std::mutex> p(process_mtx_);
            apply_params();                    // changes the audio thread has not seen yet
            st.reset(ysfx_save_state(fx.get()));
        }
        if (!st) return false;
        std::ofstream f(fs::path(dir) / "state.jsfx", std::ios::binary | std::ios::trunc);
        auto put = [&f](const auto& v) { f.write(reinterpret_cast<const char*>(&v), sizeof(v)); };
        f.write(STATE_MAGIC, 4);
        put(st->slider_count);
        for (uint32_t i = 0; i < st->slider_count; ++i) {
            put(st->sliders[i].index);
            put(st->sliders[i].value);
        }
        put((uint64_t)st->data_size);
        if (st->data_size) f.write(reinterpret_cast<const char*>(st->data), (std::streamsize)st->data_size);
        return (bool)f;
    }

    bool restore_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        midi_learn.load(dir);
        const auto file = std::filesystem::path(dir) / "state.jsfx";
        if (!fx || !std::filesystem::exists(file)) return true;
        std::ifstream f(file, std::ios::binary);
        auto get = [&f](auto& v) { return (bool)f.read(reinterpret_cast<char*>(&v), sizeof(v)); };
        char magic[4] = {0};
        uint32_t count = 0;
        if (!f.read(magic, 4) || std::memcmp(magic, STATE_MAGIC, 4) || !get(count) ||
                count > ysfx_max_sliders) return false;
        std::vector<ysfx_state_slider_t> sliders(count);
        for (auto& s : sliders)
            if (!get(s.index) || !get(s.value)) return false;
        uint64_t size = 0;
        if (!get(size) || size > MAX_STATE) return false;
        std::vector<uint8_t> data(size);
        if (size && !f.read(reinterpret_cast<char*>(data.data()), (std::streamsize)size)) return false;
        ysfx_state_t st{sliders.data(), count, data.data(), data.size()};
        std::lock_guard<std::mutex> p(process_mtx_);
        for (const Param& pr : params) dirty[pr.index].store(false);
        if (!ysfx_load_state(fx.get(), &st)) return false;
        read_values(true);
        return true;
    }

private:
    static constexpr const char* STATE_MAGIC = "JSF1";
    static constexpr uint64_t MAX_STATE = 256u * 1024 * 1024;

    struct Port { std::unique_ptr<IDspPort> port; IAudioPort* audio; };
    // a slider, fixed after load()
    struct Param {
        uint32_t index;
        std::string name;
        ysfx_slider_curve_t curve;
        std::vector<std::string> names;   // of an enum or file slider
        bool visible;
    };

    bool open_effect(const PluginRef& ref) {
        namespace fs = std::filesystem;
        JsfxPluginInfo found;
        std::error_code ec;
        if (!ref.path.empty() && fs::is_regular_file(ref.path, ec)) {
            found.path = ref.path;
            // the root the file is in
            for (const std::string& r : JsfxScanner::roots()) {
                const std::string rel = fs::path(ref.path).lexically_relative(r).generic_string();
                if (!rel.empty() && rel.compare(0, 2, "..")) { found.root = r; break; }
            }
        } else {
            for (const JsfxPluginInfo& p : JsfxScanner().scan())
                if (p.id == ref.id) { found = p; break; }
        }
        if (found.path.empty()) {
            fprintf(stderr, "JsfxHost: \"%s\" not found\n", ref.id.c_str());
            return false;
        }
        plugin_path = found.path;

        ysfx_config_u config(ysfx_config_new());
        ysfx_register_builtin_audio_formats(config.get());
        ysfx_set_log_reporter(config.get(), &JsfxHost::log);
        if (!found.root.empty()) {
            ysfx_set_import_root(config.get(), found.root.c_str());
            const fs::path data = fs::path(found.root).parent_path() / "Data";
            if (fs::is_directory(data, ec)) ysfx_set_data_root(config.get(), data.string().c_str());
        }
        ysfx_guess_file_roots(config.get(), plugin_path.c_str());   // only fills what is not set

        fx.reset(ysfx_new(config.get()));                          // takes its own reference
        bool ok = fx && ysfx_load_file(fx.get(), plugin_path.c_str(), 0);
#ifndef NOGUI
        use_gfx = ok && window_factory && ysfx_has_section(fx.get(), ysfx_section_gfx) &&
                  ysfx_compile(fx.get(), 0);
#endif
        // a broken @gfx still leaves the sound and the sliders
        if (ok && !use_gfx) ok = ysfx_compile(fx.get(), ysfx_compile_no_gfx);
        if (!ok) {
            fprintf(stderr, "JsfxHost: can not load \"%s\"\n", plugin_path.c_str());
            return false;
        }
        return true;
    }

    static void log(intptr_t, ysfx_log_level level, const char* message) {
        if (level != ysfx_log_info)
            fprintf(stderr, "JsfxHost: %s: %s\n", ysfx_log_level_string(level), message);
    }

    bool init_engine() {
        const char* n = ysfx_get_name(fx.get());
        plugin_name = n && *n ? n : plugin_id;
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
        engine->set_process_callback(&JsfxHost::process_wrapper, this);
        return true;
    }

    static std::string port_name(const char* dir, int i, int n) {
        if (n == 2) return std::string(dir) + (i == 0 ? "_L" : "_R");
        return n == 1 ? std::string(dir) : std::string(dir) + "_" + std::to_string(i + 1);
    }

    // JSFX does not declare MIDI: look for the functions. With imports we can
    // not tell without reading them too, so the ports are there then.
    bool uses_midi() const {
        std::ifstream f(plugin_path);
        for (std::string line; std::getline(f, line);)
            if (line.find("midirecv") != std::string::npos || line.find("midisend") != std::string::npos ||
                    line.find("midisyx") != std::string::npos || line.compare(0, 7, "import ") == 0)
                return true;
        return false;
    }

    bool init_ports() {
        for (int in = 1; in >= 0; --in) {
            const int n = (int)std::min<uint32_t>(ysfx_max_channels,
                in ? ysfx_get_num_inputs(fx.get()) : ysfx_get_num_outputs(fx.get()));
            auto& dst = in ? audio_in : audio_out;
            for (int i = 0; i < n; ++i) {
                auto port = engine->create_audio_port(port_name(in ? "in" : "out", i, n), in);
                auto* a = dynamic_cast<IAudioPort*>(port.get());
                if (!a) return false;
                dst.push_back({std::move(port), a});
            }
        }
        if (uses_midi()) {
            midi_in_port = engine->create_midi_port("midi_in", true);
            midi_in = dynamic_cast<IMidiPort*>(midi_in_port.get());
            midi_out_port = engine->create_midi_port("midi_out", false);
            midi_out = dynamic_cast<IMidiPort*>(midi_out_port.get());
        }
        in_ptrs.assign(audio_in.size(), nullptr);
        out_ptrs.assign(audio_out.size(), nullptr);
        return true;
    }

    void init_params() {
        for (uint32_t i = 0; i < ysfx_max_sliders; ++i) {
            if (!ysfx_slider_exists(fx.get(), i)) continue;
            Param p{};
            p.index = i;
            const char* n = ysfx_slider_get_name(fx.get(), i);
            p.name = n && *n ? n : "Slider " + std::to_string(i + 1);
            ysfx_slider_get_curve(fx.get(), i, &p.curve);
            if (ysfx_slider_is_enum(fx.get(), i)) {
                const uint32_t size = ysfx_slider_get_enum_size(fx.get(), i);
                for (uint32_t k = 0; k < size; ++k) p.names.push_back(ysfx_slider_get_enum_name(fx.get(), i, k));
            }
            p.visible = ysfx_slider_is_initially_visible(fx.get(), i);
            params.push_back(std::move(p));
        }
    }

    void activate_effect() {
        const uint32_t sr = engine->sample_rate() ? engine->sample_rate() : 48000;
        sample_rate = sr;
        ysfx_set_sample_rate(fx.get(), sr);
        ysfx_set_block_size(fx.get(), engine->buffer_size() ? engine->buffer_size() : 1024);
        ysfx_set_midi_capacity(fx.get(), 65536, false);    // no allocation while running
        ysfx_init(fx.get());
        read_values(true);
        latency = (uint32_t)std::max(0.0, ysfx_get_pdc_delay(fx.get()));
        engine->set_latency(latency);
    }

    // the values the effect has now. A pending change of the host wins.
    void read_values(bool all) {
        for (const Param& p : params)
            if (all || !dirty[p.index].load(std::memory_order_acquire))
                shown_value[p.index].store((float)ysfx_slider_get_value(fx.get(), p.index));
    }

    void apply_params() {
        if (!any_dirty.exchange(false, std::memory_order_acquire)) return;
        for (const Param& p : params)
            if (dirty[p.index].exchange(false))
                ysfx_slider_set_value(fx.get(), p.index, pending[p.index].load(), true);
    }

    static void process_wrapper(uint32_t nframes, void* userdata) {
        static_cast<JsfxHost*>(userdata)->process(nframes);
    }

    void silence(uint32_t nframes) {
        for (auto& o : audio_out)
            std::memset(o.audio->audio_buffer(nframes), 0, nframes * sizeof(float));
        if (midi_out) midi_out->midi_buffer(nframes)->clear();
    }

    void process(uint32_t nframes) {
        if (shutdown.load(std::memory_order_acquire) || !fx) return;
        std::unique_lock<std::mutex> l(process_mtx_, std::try_to_lock);
        if (!l.owns_lock() || nframes > max_frames) { silence(nframes); return; }

        for (size_t i = 0; i < audio_in.size(); ++i) in_ptrs[i] = audio_in[i].audio->audio_buffer(nframes);
        for (size_t i = 0; i < audio_out.size(); ++i) out_ptrs[i] = audio_out[i].audio->audio_buffer(nframes);

        apply_params();

        const HostTransport transport = engine->transport();
        ysfx_time_info_t t{};
        t.tempo = transport.tempo;
        t.playback_state = transport.playing ? ysfx_playback_playing : ysfx_playback_paused;
        t.time_position = transport.has_position ? (double)transport.frame / sample_rate
                                                 : (double)sample_pos / sample_rate;
        t.beat_position = transport.has_position ? transport.position
                                                 : t.time_position * t.tempo / 60.0;
        t.time_signature[0] = transport.numerator;
        t.time_signature[1] = transport.denominator;
        ysfx_set_time_info(fx.get(), &t);
        sample_pos += nframes;

        midi_learn.read(ctrl_in, nframes);
        if (midi_in) {
            IMidiBuffer* mb = midi_in->midi_buffer(nframes);
            const uint32_t n = mb->event_count();
            for (uint32_t i = 0; i < n; ++i) {
                DspMidiEvent ev;
                if (!mb->get_event(i, ev) || ev.size == 0) continue;
                if (midi_learn.midi(ev.data, ev.size)) continue;
                const ysfx_midi_event_t m{0, std::min(ev.frame, nframes - 1), ev.size, ev.data};
                ysfx_send_midi(fx.get(), &m);
            }
        }

        ysfx_process_float(fx.get(), in_ptrs.data(), out_ptrs.data(),
                           (uint32_t)in_ptrs.size(), (uint32_t)out_ptrs.size(), nframes);

        // drain even without a port, so nothing piles up
        IMidiBuffer* out = midi_out ? midi_out->midi_buffer(nframes) : nullptr;
        if (out) out->clear();
        ysfx_midi_event_t m;
        while (ysfx_receive_midi(fx.get(), &m))
            if (out) out->write_event(std::min(m.offset, nframes - 1), m.data, m.size);

        read_values(false);                    // sliders the effect moved itself
        const uint32_t lat = (uint32_t)std::max(0.0, ysfx_get_pdc_delay(fx.get()));
        if (lat != latency) { latency = lat; engine->set_latency(lat); }
    }

    HostActions::CtrlInfo ctrl_info(const Param& p) const {
        HostActions::CtrlInfo c;
        c.port = p.index;
        c.symbol = "slider" + std::to_string(p.index + 1);
        c.name = p.name;
        const float a = (float)p.curve.min, b = (float)p.curve.max;
        c.min = std::min(a, b);                // JSFX allows reversed ranges
        c.max = std::max(a, b);
        c.def = (float)p.curve.def;
        if (!p.names.empty()) {
            c.stepped = c.list = true;
            c.steps = (uint32_t)p.names.size() - 1;
        } else if (p.curve.inc > 0 && c.max > c.min) {
            const double steps = std::round((c.max - c.min) / p.curve.inc);
            if (steps >= 1 && steps <= 200) { c.stepped = true; c.steps = (uint32_t)steps; }
        }
        c.log = !c.stepped && p.curve.shape == 1 && c.min > 0.0f;   // 1: logarithmic
        return c;
    }

    void list_controls(std::vector<HostActions::CtrlInfo>& out) {
        for (const Param& p : params)
            if (p.visible) out.push_back(ctrl_info(p));
    }

    const Param* find_param(uint32_t port) const {
        for (const Param& p : params)
            if (p.index == port) return &p;
        return nullptr;
    }

    std::string param_text(uint32_t port, float v) {
        const Param* p = find_param(port);
        if (!p) return {};
        if (!p->names.empty()) {
            const long i = std::lround(v - std::min(p->curve.min, p->curve.max));
            return i >= 0 && i < (long)p->names.size() ? p->names[i] : std::string();
        }
        // as many digits as the increment needs
        int digits = p->curve.inc > 0 ? 0 : 2;
        for (double inc = p->curve.inc; inc > 0 && digits < 4 && std::fabs(inc - std::round(inc)) > 1e-6; inc *= 10)
            ++digits;
        char buf[32];
        snprintf(buf, sizeof(buf), "%.*f", digits, v);
        return buf;
    }

    void set_control(uint32_t port, float v) {
        const Param* p = find_param(port);
        if (!p) return;
        const double lo = std::min(p->curve.min, p->curve.max), hi = std::max(p->curve.min, p->curve.max);
        double x = std::min(hi, std::max(lo, (double)v));
        if (p->curve.inc > 0) x = std::min(hi, lo + std::round((x - lo) / p->curve.inc) * p->curve.inc);
        pending[port].store((float)x);
        shown_value[port].store((float)x);
        dirty[port].store(true, std::memory_order_release);
        any_dirty.store(true, std::memory_order_release);
    }

    float get_control(uint32_t port) {
        return port < ysfx_max_sliders ? shown_value[port].load() : 0.0f;
    }

    // MIDI learn works for an effect without MIDI input too
    void init_midi_learn() {
        std::vector<HostActions::CtrlInfo> list;
        list_controls(list);
        midi_learn.set_params(list);
        if (list.empty() || midi_in) return;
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

    // the window with @gfx, the parameters in a window beside it
    void init_gfx_window() {
#ifndef NOGUI
        if (!use_gfx) return;
        uint32_t dim[2] = {0, 0};
        ysfx_get_gfx_dim(fx.get(), dim);
        int w = dim[0] ? (int)dim[0] : 640, h = dim[1] ? (int)dim[1] : 400;
        if (has_start_geo && start_geo.w > 0 && start_geo.h > 0) { w = start_geo.w; h = start_geo.h; }
        window = window_factory();
        if (!window || !window->create(w, h, plugin_name)) { window.reset(); return; }
        view = view_factory ? view_factory() : std::make_unique<JsfxGfxViewX11>();
        if (!view->open(fx.get(), window->native(), w, h, [this]() { return shutdown_requested.load(); })) {
            view.reset();
            window->destroy();
            window.reset();
            return;
        }
        window->set_resize_callback([this](int nw, int nh) {
            req_w.store(nw);
            req_h.store(nh);
            request_resize.store(true);
        });
        finish_window(w, h);
        if (param_window_factory) {
            ParamModel m = param_model();
            if (!m.params.empty()) window->attach_param_window(param_window_factory(std::move(m)));
        }
        if (!start_hidden) show_gui();
#endif
    }

    // callbacks and position of the window, once it is created
    void finish_window(int w, int h) {
        window->set_hidden_callback([this]() { if (shown.load()) user_hidden.store(true); });
        if (has_start_geo) {
            UiGeometry g;
            g.x = start_geo.x; g.y = start_geo.y; g.w = w; g.h = h;
            window->set_start_geometry(g);
        }
        has_gui.store(true);
    }

    // no @gfx: the list of the parameters is the GUI
    void init_param_window() {
        if (!param_window_factory || has_gui.load()) return;
        ParamModel m = param_model();
        if (m.params.empty()) return;
        window = param_window_factory(std::move(m));
        if (!window) return;
        const int h = window->preferred_height() > 0 ? window->preferred_height() : 600;
        if (!window->create(560, h, plugin_name)) { window.reset(); return; }
        finish_window(start_geo.w, start_geo.h);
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
#ifndef NOGUI
        view.reset();                          // before the window it is in
#endif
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
#ifndef NOGUI
        if (view) {
            if (request_resize.exchange(false)) view->resize(req_w.load(), req_h.load());
            view->pump(shown.load());
        }
#endif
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
        e.format = "jsfx";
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
    ysfx_u fx;
    std::string plugin_id, plugin_name, plugin_path, action_name;
    uint32_t max_frames = MAX_BLOCK_LENGTH, latency = 0;
    double sample_rate = 48000;
    uint64_t sample_pos = 0;

    std::vector<Port> audio_in, audio_out;
    std::unique_ptr<IDspPort> midi_in_port, midi_out_port, ctrl_port;
    IMidiPort* midi_in = nullptr;
    IMidiPort* midi_out = nullptr;
    IMidiPort* ctrl_in = nullptr;           // MIDI learn of an effect without MIDI input
    std::vector<const float*> in_ptrs;
    std::vector<float*> out_ptrs;

    std::vector<Param> params;
    std::atomic<float> shown_value[ysfx_max_sliders] = {};
    std::atomic<float> pending[ysfx_max_sliders] = {};
    std::atomic<bool> dirty[ysfx_max_sliders] = {};
    std::atomic<bool> any_dirty{false};

    std::function<std::unique_ptr<IHostWindow>()> window_factory;
    std::unique_ptr<IHostWindow> window;
#ifndef NOGUI
    std::unique_ptr<JsfxGfxView> view;
    std::function<std::unique_ptr<JsfxGfxView>()> view_factory;
#endif
    bool use_gfx = false;
    std::atomic<bool> request_resize{false};
    std::atomic<int> req_w{0}, req_h{0};
    MainThreadRunner runner_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::recursive_mutex main_mtx;
    std::mutex process_mtx_;
    bool start_hidden = false, exit_on_close = false, has_start_geo = false;
    struct { int x = 0, y = 0, w = 0, h = 0; } start_geo;
    std::atomic<bool> run{false}, is_down{false}, closed{false}, shutdown{false}, shutdown_requested{false};
    std::atomic<bool> has_gui{false}, shown{false}, user_hidden{false};
    std::atomic<int> want_visible{0};
    ParamWindowFactory param_window_factory;
    MidiLearn midi_learn;
};
