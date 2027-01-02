
/*
 * Vst2Host.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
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
#include "Vst2Scanner.hpp"
#include "IHostWindow.hpp"
#include "ParamModel.hpp"

/****************************************************************
    Vst2Host - host a VST2 plugin, the counterpart of ClapHost.

    load(), initUi(), runUi() and the state calls belong to one
    thread, the UI thread of MultiHost.
****************************************************************/

class Vst2Host : public IPluginInstance {
public:
    using MainThreadRunner = std::function<bool(std::function<bool()>)>;

    Vst2Host() { engine = std::make_unique<DummyEngine>(); }
    ~Vst2Host() { closeHost(); }

    Vst2Host(const Vst2Host&) = delete;
    Vst2Host& operator=(const Vst2Host&) = delete;

    PluginFormat format() const override { return PluginFormat::VST2; }
    void set_engine(std::unique_ptr<IDspEngine> e) override { engine = std::move(e); }
    void setHostActions(HostActions* a) override { actions_ = a ? a : &HostActions::global(); }
    void set_window_factory(std::function<std::unique_ptr<IHostWindow>()> f) { window_factory = std::move(f); }
    void set_main_thread_runner(MainThreadRunner r) { runner_ = std::move(r); }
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
        if (ref.format != PluginFormat::VST2 || ref.id.empty()) return false;
        plugin_id = ref.id;
        const bool ok = open_library(ref) && init_engine() && init_ports();
        if (!ok) { closeHost(); return false; }
        init_params();
        activate_plugin();
        init_midi_learn();
        return true;
    }

    bool initUi() override {
        init_gui();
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
        if (io_changed.exchange(false)) engine->set_latency((uint32_t)std::max(0, fx->initialDelay));
        if (values_changed.exchange(false)) read_values();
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
        if (fx) {
            if (active) {
                dispatch(effStopProcess);
                dispatch(effMainsChanged, 0, 0);
                active = false;
            }
            dispatch(effClose);
            fx = nullptr;
        }
        engine->close();
        audio_in.clear();
        audio_out.clear();
        midi_in_port.reset();
        ctrl_port.reset();
        ctrl_in = nullptr;
        midi_out_port.reset();
        if (lib) { dlclose(lib); lib = nullptr; }
        is_down.store(true);
    }

    // one file in dir: 'C' and the chunk of the plugin, or 'P' and the parameters
    bool save_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec || !fx) return false;
        midi_learn.save(dir);
        std::ofstream f(fs::path(dir) / "state.vst2", std::ios::binary | std::ios::trunc);
        if (fx->flags & vst2::flagsProgramChunks) {
            void* data = nullptr;
            const intptr_t size = dispatch(vst2::effGetChunkOp, 0, 0, &data);
            if (size <= 0 || !data) return false;
            f.put('C');
            f.write(static_cast<const char*>(data), (std::streamsize)size);
        } else {
            f.put('P');
            for (int i = 0; i < fx->numParams; ++i) {
                const float v = fx->getParameter(fx, i);
                f.write(reinterpret_cast<const char*>(&v), sizeof(v));
            }
        }
        return (bool)f;
    }

    bool restore_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        midi_learn.load(dir);
        const auto file = std::filesystem::path(dir) / "state.vst2";
        if (!fx || !std::filesystem::exists(file)) return true;
        std::ifstream f(file, std::ios::binary);
        std::string blob((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (blob.size() < 2) return false;
        if (blob[0] == 'C' && (fx->flags & vst2::flagsProgramChunks)) {
            dispatch(vst2::effSetChunkOp, 0, (intptr_t)(blob.size() - 1), &blob[1]);
        } else if (blob[0] == 'P') {
            const int n = std::min<int>(fx->numParams, (int)((blob.size() - 1) / sizeof(float)));
            for (int i = 0; i < n; ++i) {
                float v;
                std::memcpy(&v, &blob[1 + i * sizeof(float)], sizeof(v));
                fx->setParameter(fx, i, v);
            }
        } else {
            return false;
        }
        read_values();
        return true;
    }

private:
    static constexpr int MAX_EVENTS = 1024;
    // VstEvents with room for more than two events
    struct Events { int numEvents; void* reserved; VstEvent* events[MAX_EVENTS]; };
    struct Port { std::unique_ptr<IDspPort> port; IAudioPort* audio; };

    intptr_t dispatch(int op, int index = 0, intptr_t value = 0, void* ptr = nullptr, float opt = 0.0f) {
        return fx ? fx->dispatcher(fx, op, index, value, ptr, opt) : 0;
    }

    // the given file, else the one the scanner finds for the id
    bool open_library(const PluginRef& ref) {
        std::string path = ref.path;
        if (path.empty() || !std::filesystem::exists(path)) {
            path.clear();
            for (const Vst2PluginInfo& p : Vst2Scanner().scan())
                if (p.id == ref.id) { path = p.path; break; }
        }
        if (!path.empty() && !Vst2Scanner::is_program(path)) lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        const vst2::Entry entry = lib ? Vst2Scanner::entry_of(lib) : nullptr;
        if (entry) {
            loading() = this;                  // the plugin calls back before we have it
            AEffect* e = entry(&Vst2Host::master);
            if (e && e->magic == kEffectMagic) {
                fx = e;
                fx->user = this;
                dispatch(effOpen);
            }
            loading() = nullptr;
        }
        if (!fx) {
            fprintf(stderr, "Vst2Host: can not load \"%s\"\n", ref.id.c_str());
            return false;
        }
        plugin_path = path;
        return true;
    }

    bool init_engine() {
        char buf[256] = {0};
        dispatch(effGetEffectName, 0, 0, buf);
        buf[255] = 0;
        plugin_name = buf[0] ? buf : plugin_id.substr(std::min<size_t>(9, plugin_id.size()));
        if (!engine->open(plugin_name)) return false;
        max_frames = std::max<uint32_t>(8192, engine->buffer_size());
        engine->set_process_callback(&Vst2Host::process_wrapper, this);
        return true;
    }

    bool can_do(const char* what) {
        return dispatch(effCanDo, 0, 0, const_cast<char*>(what)) > 0;
    }

    static std::string port_name(const char* dir, int i, int n) {
        if (n == 2) return std::string(dir) + (i == 0 ? "_L" : "_R");
        return n == 1 ? std::string(dir) : std::string(dir) + "_" + std::to_string(i + 1);
    }

    bool init_ports() {
        for (int in = 1; in >= 0; --in) {
            const int n = in ? fx->numInputs : fx->numOutputs;
            auto& dst = in ? audio_in : audio_out;
            for (int i = 0; i < n; ++i) {
                auto port = engine->create_audio_port(port_name(in ? "in" : "out", i, n), in);
                auto* a = dynamic_cast<IAudioPort*>(port.get());
                if (!a) return false;
                dst.push_back({std::move(port), a});
            }
        }
        if ((fx->flags & effFlagsIsSynth) || wants_midi || can_do("receiveVstMidiEvent")) {
            midi_in_port = engine->create_midi_port("midi_in", true);
            midi_in = dynamic_cast<IMidiPort*>(midi_in_port.get());
        }
        if (can_do("sendVstMidiEvent") || can_do("sendVstEvents")) {
            midi_out_port = engine->create_midi_port("midi_out", false);
            midi_out = dynamic_cast<IMidiPort*>(midi_out_port.get());
        }
        in_ptrs.assign(audio_in.size(), nullptr);
        out_ptrs.assign(audio_out.size(), nullptr);
        scratch.assign(audio_in.size(), std::vector<float>(max_frames, 0.0f));
        midi_events.assign(MAX_EVENTS, VstMidiEvent{});
        return true;
    }

    void activate_plugin() {
        const uint32_t sr = engine->sample_rate() ? engine->sample_rate() : 48000;
        time_info.sampleRate = sr;
        // until the first block, see update_time_info()
        time_info.tempo = 120.0;
        time_info.timeSigNumerator = time_info.timeSigDenominator = 4;
        time_info.flags = kVstTempoValid | kVstTimeSigValid;
        dispatch(effSetSampleRate, 0, 0, nullptr, (float)sr);
        dispatch(effSetBlockSize, 0, (intptr_t)max_frames);
        dispatch(effMainsChanged, 0, 1);
        dispatch(effStartProcess);
        active = true;
        engine->set_latency((uint32_t)std::max(0, fx->initialDelay));
    }

    static void process_wrapper(uint32_t nframes, void* userdata) {
        static_cast<Vst2Host*>(userdata)->process(nframes);
    }

    void process(uint32_t nframes) {
        if (shutdown.load(std::memory_order_acquire) || !fx) return;
        audio_thread_flag() = true;
        for (size_t i = 0; i < audio_out.size(); ++i)
            out_ptrs[i] = audio_out[i].audio->audio_buffer(nframes);
        if (nframes <= max_frames) {
            // no input in the memory of an output
            for (size_t i = 0; i < audio_in.size(); ++i) {
                float* b = audio_in[i].audio->audio_buffer(nframes);
                if (std::find(out_ptrs.begin(), out_ptrs.end(), b) != out_ptrs.end()) {
                    std::memcpy(scratch[i].data(), b, nframes * sizeof(float));
                    b = scratch[i].data();
                }
                in_ptrs[i] = b;
            }
        }
        for (float* p : out_ptrs) std::memset(p, 0, nframes * sizeof(float));
        if (nframes <= max_frames) {
            cur_nframes = nframes;
            if (midi_out) midi_out->midi_buffer(nframes)->clear();
            apply_params();
            update_time_info();
            send_midi(nframes);
            if ((fx->flags & effFlagsCanReplacing) && fx->processReplacing)
                fx->processReplacing(fx, in_ptrs.data(), out_ptrs.data(), (int)nframes);
            else if (fx->process)
                fx->process(fx, in_ptrs.data(), out_ptrs.data(), (int)nframes);
            samples_run += nframes;
            cur_nframes = 0;
        }
        audio_thread_flag() = false;
    }

    void send_midi(uint32_t nframes) {
        midi_learn.read(ctrl_in, nframes);
        if (!midi_in) return;
        IMidiBuffer* mb = midi_in->midi_buffer(nframes);
        const uint32_t n = mb->event_count();
        events.numEvents = 0;
        for (uint32_t i = 0; i < n && events.numEvents < MAX_EVENTS; ++i) {
            DspMidiEvent ev;
            if (!mb->get_event(i, ev) || ev.size == 0 || ev.size > 3) continue;
            if (midi_learn.midi(ev.data, ev.size)) continue;
            VstMidiEvent& m = midi_events[events.numEvents];
            m = VstMidiEvent{};
            m.type = kVstMidiType;
            m.byteSize = sizeof(VstMidiEvent);
            m.deltaFrames = (int)std::min(ev.frame, nframes - 1);
            std::memcpy(m.midiData, ev.data, ev.size);
            events.events[events.numEvents++] = reinterpret_cast<VstEvent*>(&m);
        }
        if (events.numEvents) dispatch(effProcessEvents, 0, 0, &events);
    }

    void receive_midi(const VstEvents* list) {
        if (!midi_out || !cur_nframes || !list) return;
        for (int i = 0; i < list->numEvents; ++i) {
            const auto* m = reinterpret_cast<const VstMidiEvent*>(list->events[i]);
            if (!m || m->type != kVstMidiType) continue;
            const uint8_t status = (uint8_t)m->midiData[0];
            const uint32_t size = (status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0 ? 2 : 3;
            midi_out->midi_buffer(cur_nframes)->write_event(
                std::min<uint32_t>((uint32_t)std::max(0, m->deltaFrames), cur_nframes - 1),
                reinterpret_cast<const uint8_t*>(m->midiData), size);
        }
    }

    // parameters: the index is the port, the range of VST2 is 0 to 1
    void init_params() {
        const int n = std::max(0, fx->numParams);
        std::vector<std::string> names;
        for (int i = 0; i < n; ++i) {
            char buf[256] = {0};
            dispatch(effGetParamName, i, 0, buf);
            buf[255] = 0;
            names.push_back(buf[0] ? buf : "Param " + std::to_string(i + 1));
        }
        param_value.reset(new std::atomic<float>[n ? n : 1]);
        param_dirty.reset(new std::atomic<bool>[n ? n : 1]);
        defaults.assign(n, 0.0f);
        for (int i = 0; i < n; ++i) {
            defaults[i] = fx->getParameter(fx, i);
            param_value[i].store(defaults[i]);
            param_dirty[i].store(false);
        }
        std::lock_guard<std::mutex> l(params_mtx);
        param_names = std::move(names);
        param_count.store(n, std::memory_order_release);
    }

    void read_values() {
        const int n = param_count.load();
        for (int i = 0; i < n; ++i) param_value[i].store(fx->getParameter(fx, i));
    }

    void apply_params() {
        if (!any_dirty.exchange(false, std::memory_order_acquire)) return;
        const int n = param_count.load(std::memory_order_acquire);
        for (int i = 0; i < n; ++i)
            if (param_dirty[i].exchange(false)) fx->setParameter(fx, i, param_value[i].load());
    }

    void list_controls(std::vector<HostActions::CtrlInfo>& out) {
        std::lock_guard<std::mutex> l(params_mtx);
        for (size_t i = 0; i < param_names.size(); ++i) {
            HostActions::CtrlInfo c;
            c.port = (uint32_t)i;
            c.symbol = std::to_string(i);
            c.name = param_names[i];
            c.min = 0.0f;
            c.max = 1.0f;
            c.def = defaults[i];
            out.push_back(std::move(c));
        }
    }

    // the value as the plugin shows it, main thread. VST2 only knows the one it has now.
    std::string param_text(uint32_t port, float) {
        char val[256] = {0}, unit[256] = {0};
        dispatch(vst2::effGetParamDisplayOp, (int)port, 0, val);
        dispatch(vst2::effGetParamLabelOp, (int)port, 0, unit);
        val[255] = unit[255] = 0;
        std::string r = val;
        if (!r.empty() && unit[0]) r += std::string(" ") + unit;
        return r;
    }

    void set_control(uint32_t port, float v) {
        if ((int)port >= param_count.load()) return;
        param_value[port].store(std::min(1.0f, std::max(0.0f, v)));
        param_dirty[port].store(true);
        any_dirty.store(true, std::memory_order_release);
    }

    float get_control(uint32_t port) {
        return (int)port < param_count.load() ? param_value[port].load() : 0.0f;
    }

    bool editor_size(int& w, int& h) {
        vst2::EditorRect* r = nullptr;
        dispatch(effEditGetRect, 0, 0, &r);
        if (!r || r->right <= r->left || r->bottom <= r->top) return false;
        w = r->right - r->left;
        h = r->bottom - r->top;
        return true;
    }

    void init_gui() {
        if (!window_factory || !fx || !(fx->flags & effFlagsHasEditor)) return;
        int w = 640, h = 480;
        editor_size(w, h);              // some plugins know it only after effEditOpen
        window = window_factory();
        if (!window || !window->create(w, h, plugin_name)) { window.reset(); return; }
        window->set_resize_callback([this](int, int) { user_resize.store(true); });
        window->set_hidden_callback([this]() { if (shown.load()) user_hidden.store(true); });
        if (has_start_geo) {
            UiGeometry g;
            g.x = start_geo.x; g.y = start_geo.y; g.w = w; g.h = h;
            window->set_start_geometry(g);
        }
        attach_params();
        has_gui.store(true);
        last_w = w; last_h = h;
        if (!start_hidden) show_gui();
    }

    // the editor exists while the window is shown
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
        generic = true;
        has_gui.store(true);
        if (!start_hidden) show_gui();
    }

    void show_gui() {
        if (!window) return;
        window->set_transient_for(actions_->owner());
        window->show();
        if (generic) { shown.store(true); return; }
        dispatch(effEditOpen, 0, 0, reinterpret_cast<void*>(window->native()));
        editor_open = true;
        int w = 0, h = 0;
        if (editor_size(w, h)) { last_w = w; last_h = h; window->resize(w, h); }
        window->is_resizeable(false);
        shown.store(true);
    }

    void hide_gui() {
        shown.store(false);
        if (editor_open) dispatch(effEditClose);
        editor_open = false;
        if (window) window->hide();
    }

    void close_gui() {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        has_gui.store(false);
        hide_gui();
        if (window) { window->destroy(); window.reset(); }
        generic = false;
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
        if (request_resize.exchange(false)) {
            last_w = req_w.load(); last_h = req_h.load();
            window->resize(last_w, last_h);
        }
        if (user_resize.exchange(false)) window->resize(last_w, last_h);   // fixed size
        if (editor_open) dispatch(effEditIdle);
    }

    static Vst2Host*& loading() { static thread_local Vst2Host* h = nullptr; return h; }
    static bool& audio_thread_flag() { static thread_local bool f = false; return f; }

    static intptr_t master(AEffect* e, int32_t op, int32_t index, intptr_t value, void* ptr, float opt) {
        if (op == audioMasterVersion) return 2400;
        Vst2Host* s = e && e->user ? static_cast<Vst2Host*>(e->user) : loading();
        return s ? s->on_master(op, index, value, ptr, opt) : 0;
    }

    intptr_t on_master(int32_t op, int32_t index, intptr_t value, void* ptr, float opt) {
        switch (op) {
            case audioMasterAutomate:            // a knob turned in the GUI of the plugin
                if (index >= 0 && index < param_count.load()) param_value[index].store(opt);
                return 0;
            case audioMasterUpdateDisplay: values_changed.store(true); return 1;
            case audioMasterIOChanged:     io_changed.store(true); return 1;
            case audioMasterWantMidi:      wants_midi = true; return 1;
            case audioMasterGetSampleRate: return (intptr_t)time_info.sampleRate;
            case audioMasterGetBlockSize:  return (intptr_t)max_frames;
            case audioMasterGetCurrentProcessLevel: return audio_thread_flag() ? 2 : 1;
            case audioMasterGetTime:
                return reinterpret_cast<intptr_t>(&time_info);
            case audioMasterProcessEvents:
                receive_midi(static_cast<const VstEvents*>(ptr));
                return 1;
            case audioMasterSizeWindow:
                if (index <= 0 || value <= 0) return 0;
                req_w.store(index);
                req_h.store((int)value);
                request_resize.store(true);
                return 1;
            case audioMasterGetVendorString:
                if (ptr) std::strcpy(static_cast<char*>(ptr), "brummer");
                return 1;
            case audioMasterGetProductString:
                if (ptr) std::strcpy(static_cast<char*>(ptr), "Luma");
                return 1;
            case audioMasterCanDo: {
                const char* s = static_cast<const char*>(ptr);
                if (!s) return 0;
                for (const char* k : {"sendVstEvents", "sendVstMidiEvent", "receiveVstEvents",
                                      "receiveVstMidiEvent", "sendVstTimeInfo", "sizeWindow"})
                    if (!std::strcmp(s, k)) return 1;
                return 0;
            }
            default: return 0;
        }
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
        e.format = "vst2";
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

    // realtime thread, before the plugin processes a block
    void update_time_info() {
        const HostTransport t = engine->transport();
        time_info.tempo = t.tempo;
        time_info.timeSigNumerator = t.numerator;
        time_info.timeSigDenominator = t.denominator;
        time_info.flags = kVstTempoValid | kVstTimeSigValid;
        if (t.playing) time_info.flags |= kVstTransportPlaying;
        if (t.has_position) {
            time_info.flags |= kVstPpqPosValid | kVstBarsValid;
            time_info.ppqPos = t.position;
            time_info.barStartPos = t.bar_start();
        }
        time_info.samplePos = t.has_position ? static_cast<double>(t.frame) : samples_run;
    }

    std::unique_ptr<IDspEngine> engine;
    double samples_run = 0.0;
    HostActions* actions_ = &HostActions::global();
    void* lib = nullptr;
    AEffect* fx = nullptr;
    std::string plugin_id, plugin_name, plugin_path, action_name;
    uint32_t max_frames = 8192, cur_nframes = 0;
    bool active = false, wants_midi = false;

    std::vector<Port> audio_in, audio_out;
    std::unique_ptr<IDspPort> midi_in_port, midi_out_port;
    IMidiPort* midi_in = nullptr;
    IMidiPort* midi_out = nullptr;
    std::vector<float*> in_ptrs, out_ptrs;
    std::vector<std::vector<float>> scratch;
    std::vector<VstMidiEvent> midi_events;
    Events events{};
    VstTimeInfo time_info{};

    std::mutex params_mtx;
    std::vector<std::string> param_names;
    std::vector<float> defaults;
    std::unique_ptr<std::atomic<float>[]> param_value;
    std::unique_ptr<std::atomic<bool>[]> param_dirty;
    std::atomic<bool> any_dirty{false};
    std::atomic<int> param_count{0};

    std::function<std::unique_ptr<IHostWindow>()> window_factory;
    std::unique_ptr<IHostWindow> window;
    MainThreadRunner runner_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::recursive_mutex main_mtx;
    bool start_hidden = false, exit_on_close = false, has_start_geo = false, editor_open = false;
    struct { int x = 0, y = 0, w = 0, h = 0; } start_geo;
    int last_w = 0, last_h = 0;
    std::atomic<bool> run{false}, is_down{false}, closed{false}, shutdown{false}, shutdown_requested{false};
    std::atomic<bool> has_gui{false}, shown{false}, user_hidden{false}, user_resize{false};
    ParamWindowFactory param_window_factory;
    MidiLearn midi_learn;
    std::unique_ptr<IDspPort> ctrl_port;     // MIDI learn of a plugin without MIDI input
    IMidiPort* ctrl_in = nullptr;
    bool generic = false;                   // window is our editor
    std::atomic<bool> request_resize{false}, io_changed{false}, values_changed{false};
    std::atomic<int> want_visible{0}, req_w{0}, req_h{0};
};
