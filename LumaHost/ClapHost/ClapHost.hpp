
/*
 * ClapHost.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <clap/clap.h>

#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <mutex>
#include <poll.h>
#include <thread>
#include <unordered_map>
#include <vector>

#include "IDspEngine.hpp"
#include "IPluginInstance.hpp"
#include "HostActions.hpp"
#include "DummyEngine.hpp"
#include "ClapScanner.hpp"
#include "IHostWindow.hpp"
#include "ParamModel.hpp"

/****************************************************************
    ClapHost.hpp - host one CLAP plugin, the CLAP counterpart of LV2Host.

    The engine (IDspEngine) gives the ports and calls process(), the
    plugin is driven from there. The GUI is embedded (X11) into the window
    of an IHostWindow, the host gives the timers and file descriptors that
    plugin GUIs need. The parameters of the plugin are the controls of
    HostActions (ParamSlots): the id of a CLAP parameter is the "port".

    Threads:  the audio thread runs process() (start_processing, process),
              everything else is the "main thread" of CLAP: load(), the
              state, the GUI, runUi(), closeHost(). Luma has no main thread
              of its own, is_main_thread() answers: not the audio thread.
              The GUI is driven from runUi(): what other threads ask for (show,
              hide, a new size) is only noted and done there.
****************************************************************/

class ClapHost : public IPluginInstance {
public:
    ClapHost() {
        engine = std::make_unique<DummyEngine>();
        host_.clap_version = CLAP_VERSION;
        host_.host_data = this;
        host_.name = "Luma";
        host_.vendor = "brummer";
        host_.url = "https://github.com/brummer10/Luma";
        host_.version = "0.1.0";
        host_.get_extension = &ClapHost::host_get_extension;
        host_.request_restart = &ClapHost::host_request_restart;
        host_.request_process = &ClapHost::host_request_process;
        host_.request_callback = &ClapHost::host_request_callback;
    }

    ~ClapHost() { closeHost(); }

    ClapHost(const ClapHost&) = delete;
    ClapHost& operator=(const ClapHost&) = delete;

/****************************************************************
                    IPluginInstance
****************************************************************/

    PluginFormat format() const override { return PluginFormat::CLAP; }

    void set_engine(std::unique_ptr<IDspEngine> e) override { engine = std::move(e); }
    void setHostActions(HostActions* a) override { actions_ = a ? a : &HostActions::global(); }

    // the window of the GUI comes from the owner of the host (the toolkit), set before initUi()
    void set_window_factory(std::function<std::unique_ptr<IHostWindow>()> f) {
        window_factory = std::move(f);
    }

    // runs a call in the thread of runUi() and waits for it; without it (tests)
    // the caller has to be that thread
    using MainThreadRunner = std::function<bool(std::function<bool()>)>;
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
        if (ref.format != PluginFormat::CLAP || ref.id.empty()) return false;
        plugin_id = ref.id;
        const bool ok = open_library(ref) && init_engine() && init_plugin() && init_params()
                        && init_ports() && activate_plugin();
        if (!ok) closeHost();
        else init_midi_learn();
        return ok;
    }

    // the engine runs from here on
    bool initUi() override {
        init_gui();                 // a plugin without a (usable) GUI runs without it
        init_param_window();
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
        if (!plugin) return;
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        if (callback_requested.exchange(false) && plugin->on_main_thread)
            plugin->on_main_thread(plugin);
        if (latency_changed.exchange(false)) update_latency();
        midi_learn.poll([this](uint32_t port, float v) { set_control(port, v); });
        const int rs = params_rescan.exchange(0);
        if (rs & (CLAP_PARAM_RESCAN_ALL | CLAP_PARAM_RESCAN_INFO)) build_params();
        else if (rs & CLAP_PARAM_RESCAN_VALUES) refresh_values();
        service_gui();
        service_timers();
        service_fds();
    }

    void request_shutdown() override {
        shutdown_requested.store(true, std::memory_order_release);
    }

    void closeHost() override {
        if (closed.exchange(true)) return;
        alive_->store(false);
        shutdown.store(true, std::memory_order_release);
        unregister_host_actions();
        // no process() runs after this
        engine->deactivate();
        close_gui();
        if (plugin) {
            if (processing) {
                // an [audio-thread] call; process() has ended, so this thread takes that role
                AudioScope scope;
                if (plugin->stop_processing) plugin->stop_processing(plugin);
                processing = false;
            }
            if (activated && plugin->deactivate) plugin->deactivate(plugin);
            activated = false;
            plugin->destroy(plugin);
            plugin = nullptr;
        }
        engine->close();
        audio_in.clear();
        audio_out.clear();
        note_in.clear();
        ctrl_port.reset();
        ctrl_in = nullptr;
        note_out.clear();
        if (entry) {
            if (own_entry) entry->deinit();
            entry = nullptr;
        }
        if (lib) {
            dlclose(lib);
            lib = nullptr;
        }
        is_down.store(true);
    }

/****************************************************************
                    STATE
****************************************************************/

    // the state of the plugin is one file in dir
    bool save_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec) return false;
        midi_learn.save(dir);
        const clap_plugin_state_t* st = ext<clap_plugin_state_t>(CLAP_EXT_STATE);
        if (!st || !st->save) return true;         // a plugin without state: nothing to save
        std::string blob;
        clap_ostream_t os;
        os.ctx = &blob;
        os.write = [](const clap_ostream_t* s, const void* buf, uint64_t size) -> int64_t {
            static_cast<std::string*>(s->ctx)->append(static_cast<const char*>(buf), size);
            return (int64_t)size;
        };
        if (!st->save(plugin, &os)) return false;
        std::ofstream f(fs::path(dir) / "state.clap", std::ios::binary | std::ios::trunc);
        f.write(blob.data(), (std::streamsize)blob.size());
        return (bool)f;
    }

    bool restore_state(const std::string& dir) {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        midi_learn.load(dir);
        namespace fs = std::filesystem;
        const clap_plugin_state_t* st = ext<clap_plugin_state_t>(CLAP_EXT_STATE);
        const fs::path file = fs::path(dir) / "state.clap";
        if (!st || !st->load || !fs::exists(file)) return true;
        std::ifstream f(file, std::ios::binary);
        if (!f) return false;
        struct Src { std::ifstream* f; } src{&f};
        clap_istream_t is;
        is.ctx = &src;
        is.read = [](const clap_istream_t* s, void* buf, uint64_t size) -> int64_t {
            auto* in = static_cast<Src*>(s->ctx)->f;
            in->read(static_cast<char*>(buf), (std::streamsize)size);
            return (int64_t)in->gcount();
        };
        const bool ok = st->load(plugin, &is);
        refresh_values();
        return ok;
    }

private:
    // a CLAP audio port has several channels, the engine has one port for each
    struct AudioPort {
        std::vector<std::unique_ptr<IDspPort>> ports;
        std::vector<IAudioPort*> chans;
    };
    struct NotePort {
        std::unique_ptr<IDspPort> port;
        IMidiPort* midi = nullptr;
        bool clap_dialect = false;     // the plugin wants CLAP note events, no MIDI
    };

    // the events of one cycle; fixed size, process() allocates nothing
    union Event {
        clap_event_header_t header;
        clap_event_midi_t   midi;
        clap_event_note_t   note;
        clap_event_param_value_t param;
    };
    static constexpr uint32_t MAX_EVENTS = 2048;

/****************************************************************
                    LOAD
****************************************************************/

    // the .clap file: the given one; when it is gone, or has no plugin with the id
    // (the plugin was moved or updated), the scanner finds the file by the id
    bool open_library(const PluginRef& ref) {
        std::vector<std::string> candidates;
        if (!ref.path.empty()) candidates.push_back(ref.path);
        bool scanned = false;
        for (size_t i = 0; i < candidates.size() || !scanned; ++i) {
            if (i == candidates.size()) {
                scanned = true;
                for (const ClapPluginInfo& c : ClapScanner().scan())
                    if (c.id == ref.id && std::find(candidates.begin(), candidates.end(), c.path)
                            == candidates.end())
                        candidates.push_back(c.path);
                if (i == candidates.size()) break;
            }
            if (open_file(candidates[i], ref.id)) return true;
        }
        fprintf(stderr, "ClapHost: no file found for \"%s\"\n", ref.id.c_str());
        return false;
    }

    // open one file, true when it has the plugin; else nothing stays open
    bool open_file(const std::string& path, const std::string& id) {
        const bool loaded = module_loaded(path);
        void* l = dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (!l) return false;
        auto* en = static_cast<const clap_plugin_entry_t*>(dlsym(l, "clap_entry"));
        if (!en || !en->init || !en->init(path.c_str())) {
            dlclose(l);
            return false;
        }
        auto* fac = static_cast<const clap_plugin_factory_t*>(en->get_factory(CLAP_PLUGIN_FACTORY_ID));
        const clap_plugin_descriptor_t* d = nullptr;
        if (fac) {
            const uint32_t n = fac->get_plugin_count(fac);
            for (uint32_t i = 0; i < n && !d; ++i) {
                const clap_plugin_descriptor_t* c = fac->get_plugin_descriptor(fac, i);
                if (c && c->id && id == c->id) d = c;
            }
        }
        if (!d) {
            if (!loaded) en->deinit();
            dlclose(l);
            return false;
        }
        lib = l; entry = en; factory = fac; desc = d;
        own_entry = !loaded;
        plugin_path = path;
        return true;
    }

    bool init_engine() {
        plugin_name = desc->name ? desc->name : plugin_id;
        if (!engine->open(plugin_name)) return false;
        max_frames = std::max<uint32_t>(MAX_BLOCK_LENGTH, engine->buffer_size());
        engine->set_process_callback(&ClapHost::process_wrapper, this);
        return true;
    }

    bool init_plugin() {
        plugin = factory->create_plugin(factory, &host_, plugin_id.c_str());
        if (!plugin) return false;
        if (!plugin->init(plugin)) {
            plugin->destroy(plugin);
            plugin = nullptr;
            return false;
        }
        return true;
    }

    static std::string clean(const std::string& s) {
        std::string r = s;
        for (char& c : r)
            if (!isalnum((unsigned char)c) && c != '_') c = '_';
        return r;
    }

    // one name per port: in / out for the main port, the name of the port for the others
    std::string port_name(const char* dir, const clap_audio_port_info_t& info, uint32_t index,
                          uint32_t chan, std::vector<std::string>& used) const {
        std::string base = dir;
        if (index > 0) base += "_" + (info.name[0] ? clean(info.name) : std::to_string(index + 1));
        if (info.channel_count == 2) base += chan == 0 ? "_L" : "_R";
        else if (info.channel_count > 2) base += "_" + std::to_string(chan + 1);
        std::string n = base;
        for (int k = 2; std::find(used.begin(), used.end(), n) != used.end(); ++k)
            n = base + "_" + std::to_string(k);
        used.push_back(n);
        return n;
    }

    bool init_ports() {
        const auto* ap = ext<clap_plugin_audio_ports_t>(CLAP_EXT_AUDIO_PORTS);
        if (ap && ap->count && ap->get) {
            for (int in = 1; in >= 0; --in) {
                std::vector<std::string> used;
                auto& dst = in ? audio_in : audio_out;
                const uint32_t n = ap->count(plugin, in);
                for (uint32_t i = 0; i < n; ++i) {
                    clap_audio_port_info_t info;
                    if (!ap->get(plugin, i, in, &info)) return false;
                    AudioPort p;
                    for (uint32_t c = 0; c < info.channel_count; ++c) {
                        auto port = engine->create_audio_port(
                            port_name(in ? "in" : "out", info, i, c, used), in);
                        auto* a = dynamic_cast<IAudioPort*>(port.get());
                        if (!a) return false;
                        p.chans.push_back(a);
                        p.ports.push_back(std::move(port));
                    }
                    dst.push_back(std::move(p));
                }
            }
        }
        const auto* np = ext<clap_plugin_note_ports_t>(CLAP_EXT_NOTE_PORTS);
        if (np && np->count && np->get) {
            for (int in = 1; in >= 0; --in) {
                auto& dst = in ? note_in : note_out;
                const uint32_t n = np->count(plugin, in);
                for (uint32_t i = 0; i < n; ++i) {
                    clap_note_port_info_t info;
                    if (!np->get(plugin, i, in, &info)) return false;
                    NotePort p;
                    if (info.supported_dialects & CLAP_NOTE_DIALECT_MIDI) p.clap_dialect = false;
                    else if (info.supported_dialects & CLAP_NOTE_DIALECT_CLAP) p.clap_dialect = true;
                    else continue;                          // MIDI 2 only: not supported
                    std::string name = in ? "midi_in" : "midi_out";
                    if (!dst.empty()) name += "_" + std::to_string(dst.size() + 1);
                    p.port = engine->create_midi_port(name, in);
                    p.midi = dynamic_cast<IMidiPort*>(p.port.get());
                    if (!p.midi) return false;
                    dst.push_back(std::move(p));
                }
            }
        }
        // the buffer descriptions CLAP wants in every cycle, filled once
        auto prepare = [this](std::vector<AudioPort>& ports, std::vector<clap_audio_buffer_t>& bufs,
                              std::vector<std::vector<float*>>& ptrs) {
            bufs.assign(ports.size(), clap_audio_buffer_t{});
            ptrs.assign(ports.size(), {});
            for (size_t i = 0; i < ports.size(); ++i) {
                ptrs[i].assign(ports[i].chans.size(), nullptr);
                bufs[i].channel_count = (uint32_t)ports[i].chans.size();
                bufs[i].data32 = ptrs[i].data();
            }
        };
        prepare(audio_in, in_bufs, in_ptrs);
        prepare(audio_out, out_bufs, out_ptrs);
        size_t in_chans = 0;
        for (const auto& p : audio_in) in_chans += p.chans.size();
        scratch.assign(in_chans, std::vector<float>(max_frames, 0.0f));
        events.assign(MAX_EVENTS, Event{});
        return true;
    }

    bool activate_plugin() {
        const uint32_t sr = engine->sample_rate() ? engine->sample_rate() : 48000;
        if (!plugin->activate(plugin, (double)sr, 1, max_frames)) return false;
        activated = true;
        update_latency();
        return true;
    }

    void update_latency() {
        const auto* lat = ext<clap_plugin_latency_t>(CLAP_EXT_LATENCY);
        if (lat && lat->get && plugin) engine->set_latency(lat->get(plugin));
    }

    template <class T>
    const T* ext(const char* id) const {
        return plugin && plugin->get_extension
            ? static_cast<const T*>(plugin->get_extension(plugin, id)) : nullptr;
    }

/****************************************************************
                    PROCESS
****************************************************************/

    static void process_wrapper(uint32_t nframes, void* userdata) {
        static_cast<ClapHost*>(userdata)->process(nframes);
    }

    static uint32_t midi_size(uint8_t status) {
        return (status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0 ? 2 : 3;
    }

    void push_event(const Event& e) {
        if (event_count < MAX_EVENTS) events[event_count++] = e;
    }

    // the MIDI of the engine as CLAP events
    void read_midi_input(uint32_t nframes) {
        midi_learn.read(ctrl_in, nframes);
        for (uint32_t pi = 0; pi < note_in.size(); ++pi) {
            IMidiBuffer* mb = note_in[pi].midi->midi_buffer(nframes);
            const uint32_t n = mb->event_count();
            for (uint32_t i = 0; i < n; ++i) {
                DspMidiEvent ev;
                if (!mb->get_event(i, ev) || ev.size == 0 || ev.size > 3) continue;
                if (midi_learn.midi(ev.data, ev.size)) continue;
                Event e;
                std::memset(&e, 0, sizeof(e));
                e.header.size = sizeof(e);
                e.header.time = std::min(ev.frame, nframes - 1);
                e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
                e.header.flags = 0;
                if (!note_in[pi].clap_dialect) {
                    e.header.type = CLAP_EVENT_MIDI;
                    e.header.size = sizeof(clap_event_midi_t);
                    e.midi.port_index = (uint16_t)pi;
                    std::memcpy(e.midi.data, ev.data, ev.size);
                } else {
                    // note on/off only
                    const uint8_t st = ev.data[0] & 0xF0;
                    if (ev.size < 3 || (st != 0x90 && st != 0x80)) continue;
                    const bool on = st == 0x90 && ev.data[2] > 0;
                    e.header.type = on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF;
                    e.header.size = sizeof(clap_event_note_t);
                    e.note.note_id = -1;
                    e.note.port_index = (int16_t)pi;
                    e.note.channel = (int16_t)(ev.data[0] & 0x0F);
                    e.note.key = (int16_t)ev.data[1];
                    e.note.velocity = ev.data[2] / 127.0;
                }
                push_event(e);
            }
        }
    }

    static uint32_t in_size(const clap_input_events_t* l) {
        return static_cast<ClapHost*>(l->ctx)->event_count;
    }
    static const clap_event_header_t* in_get(const clap_input_events_t* l, uint32_t i) {
        auto* h = static_cast<ClapHost*>(l->ctx);
        return i < h->event_count ? &h->events[i].header : nullptr;
    }

    // events of the plugin to the MIDI output ports
    static bool out_push(const clap_output_events_t* l, const clap_event_header_t* ev) {
        auto* h = static_cast<ClapHost*>(l->ctx);
        if (ev->type == CLAP_EVENT_PARAM_VALUE) {          // a knob turned in the GUI of the plugin
            auto* pv = reinterpret_cast<const clap_event_param_value_t*>(ev);
            auto it = h->param_index.find(pv->param_id);
            if (it != h->param_index.end()) h->param_value[it->second].store((float)pv->value);
            return true;
        }
        if (h->note_out.empty() || !h->cur_nframes) return true;
        uint8_t data[3];
        uint32_t size = 3, port = 0;
        if (ev->type == CLAP_EVENT_MIDI) {
            auto* m = reinterpret_cast<const clap_event_midi_t*>(ev);
            std::memcpy(data, m->data, 3);
            size = midi_size(data[0]);
            port = m->port_index;
        } else if (ev->type == CLAP_EVENT_NOTE_ON || ev->type == CLAP_EVENT_NOTE_OFF) {
            auto* n = reinterpret_cast<const clap_event_note_t*>(ev);
            if (n->channel < 0 || n->key < 0) return true;
            data[0] = (uint8_t)((ev->type == CLAP_EVENT_NOTE_ON ? 0x90 : 0x80) | (n->channel & 0x0F));
            data[1] = (uint8_t)(n->key & 0x7F);
            data[2] = (uint8_t)std::min(127.0, std::max(0.0, n->velocity * 127.0));
            port = (uint32_t)std::max<int16_t>(0, n->port_index);
        } else {
            return true;                       // the events that have no MIDI form are dropped
        }
        if (port >= h->note_out.size()) port = 0;
        h->note_out[port].midi->midi_buffer(h->cur_nframes)->write_event(
            std::min(ev->time, h->cur_nframes - 1), data, size);
        return true;
    }

    void process(uint32_t nframes) {
        AudioScope scope;           // whatever thread calls us
        if (shutdown.load(std::memory_order_acquire) || !plugin) return;
        if (!processing) {
            if (plugin->start_processing && !plugin->start_processing(plugin)) return;
            processing = true;
        }
        cur_nframes = nframes;

        // the output buffers of the engine
        for (size_t i = 0; i < audio_out.size(); ++i)
            for (size_t c = 0; c < audio_out[i].chans.size(); ++c)
                out_ptrs[i][c] = audio_out[i].chans[c]->audio_buffer(nframes);
        // a block larger than the plugin was told: silence
        if (nframes > max_frames) {
            silence_outputs(nframes);
            return;
        }
        // the input buffers; a plugin does not get input and output in the same memory
        size_t s = 0;
        for (size_t i = 0; i < audio_in.size(); ++i) {
            for (size_t c = 0; c < audio_in[i].chans.size(); ++c, ++s) {
                float* b = audio_in[i].chans[c]->audio_buffer(nframes);
                if (aliases_output(b)) {
                    std::memcpy(scratch[s].data(), b, nframes * sizeof(float));
                    b = scratch[s].data();
                }
                in_ptrs[i][c] = b;
            }
        }
        silence_outputs(nframes);
        for (auto& np : note_out) np.midi->midi_buffer(nframes)->clear();
        event_count = 0;
        add_param_events();
        read_midi_input(nframes);

        clap_input_events_t  in_ev  { this, &ClapHost::in_size, &ClapHost::in_get };
        clap_output_events_t out_ev { this, &ClapHost::out_push };
        clap_process_t pr;
        std::memset(&pr, 0, sizeof(pr));
        clap_event_transport_t transport;
        fill_transport(transport);
        pr.transport = &transport;
        pr.steady_time = -1;
        pr.frames_count = nframes;
        pr.audio_inputs = in_bufs.empty() ? nullptr : in_bufs.data();
        pr.audio_inputs_count = (uint32_t)in_bufs.size();
        pr.audio_outputs = out_bufs.empty() ? nullptr : out_bufs.data();
        pr.audio_outputs_count = (uint32_t)out_bufs.size();
        pr.in_events = &in_ev;
        pr.out_events = &out_ev;
        const clap_process_status st = plugin->process(plugin, &pr);
        if (st == CLAP_PROCESS_ERROR) silence_outputs(nframes);
    }

    void fill_transport(clap_event_transport_t& ev) {
        const HostTransport t = engine->transport();
        std::memset(&ev, 0, sizeof(ev));
        ev.header.size = sizeof(ev);
        ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        ev.header.type = CLAP_EVENT_TRANSPORT;
        ev.flags = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
        if (t.playing) ev.flags |= CLAP_TRANSPORT_IS_PLAYING;
        ev.tempo = t.tempo;
        ev.tsig_num = static_cast<uint16_t>(t.numerator);
        ev.tsig_denom = static_cast<uint16_t>(t.denominator);
        if (!t.has_position) return;
        ev.flags |= CLAP_TRANSPORT_HAS_BEATS_TIMELINE;
        ev.song_pos_beats = static_cast<clap_beattime>(std::llround(t.position * CLAP_BEATTIME_FACTOR));
        ev.bar_start = static_cast<clap_beattime>(std::llround(t.bar_start() * CLAP_BEATTIME_FACTOR));
        ev.bar_number = static_cast<int32_t>(t.bar_number());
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

/****************************************************************
                    PARAMETERS
****************************************************************/

    // The parameters, as controls for HostActions. The id of a CLAP parameter is the
    // port, and the symbol (as a number): it does not change, the slots of ParamSlots
    // find a knob again by it. What the host sets goes to the plugin with the next
    // block as an event, what the plugin tells (its GUI) is kept for get_control().
    struct Param {
        clap_id id = 0;
        void* cookie = nullptr;
        std::string name, module;
        double min = 0, max = 1, def = 0;
        bool stepped = false, automatable = false;
        clap_param_info_flags flags = 0;
    };

    // Read the parameters of the plugin, main thread. The tables the audio thread reads
    // (ids, cookies, values, pending, dirty) are made once. A rescan later only updates
    // names and ranges: the audio thread has no lock, it must not see them change.
    void build_params() {
        params_ext = ext<clap_plugin_params_t>(CLAP_EXT_PARAMS);
        std::vector<Param> list;
        if (params_ext && params_ext->count && params_ext->get_info) {
            const uint32_t n = params_ext->count(plugin);
            for (uint32_t i = 0; i < n; ++i) {
                clap_param_info_t info;
                std::memset(&info, 0, sizeof(info));
                if (!params_ext->get_info(plugin, i, &info)) continue;
                Param p;
                p.id = info.id;
                p.cookie = info.cookie;
                p.name = info.name;
                p.module = info.module;
                p.min = info.min_value;
                p.max = info.max_value;
                p.def = info.default_value;
                p.stepped = (info.flags & CLAP_PARAM_IS_STEPPED) != 0;
                p.automatable = (info.flags & CLAP_PARAM_IS_AUTOMATABLE) != 0;
                p.flags = info.flags;
                // not the ones that are hidden or only show something
                if (info.flags & (CLAP_PARAM_IS_HIDDEN | CLAP_PARAM_IS_READONLY)) continue;
                list.push_back(std::move(p));
            }
        }
        std::lock_guard<std::mutex> l(params_mtx);
        if (params_built) {
            bool same = list.size() == param_ids.size();
            for (size_t i = 0; same && i < list.size(); ++i) same = list[i].id == param_ids[i];
            if (!same) {
                fprintf(stderr, "ClapHost: \"%s\" changed its parameters, the old ones stay\n",
                        plugin_name.c_str());
                return;
            }
            param_list = std::move(list);      // the same parameters, other names or ranges
            return;
        }
        param_list = std::move(list);
        const size_t n = param_list.size();
        param_ids.assign(n, 0);
        param_cookies.assign(n, nullptr);
        param_value.reset(new std::atomic<float>[n ? n : 1]);
        param_pending.reset(new std::atomic<float>[n ? n : 1]);
        param_dirty.reset(new std::atomic<bool>[n ? n : 1]);
        for (size_t i = 0; i < n; ++i) {
            param_ids[i] = param_list[i].id;
            param_cookies[i] = param_list[i].cookie;
            param_index[param_list[i].id] = (uint32_t)i;
            param_value[i].store((float)param_list[i].def);
            param_pending[i].store(0.0f);
            param_dirty[i].store(false);
        }
        any_param_dirty.store(false);
        params_built = true;
        param_count.store(n, std::memory_order_release);
        read_values_locked();
    }

    // the values of the plugin now (the host was told that they changed, a state was loaded)
    void refresh_values() {
        std::lock_guard<std::mutex> l(params_mtx);
        read_values_locked();
    }

    void read_values_locked() {
        if (!params_ext || !params_ext->get_value) return;
        for (size_t i = 0; i < param_list.size(); ++i) {
            double v;
            if (params_ext->get_value(plugin, param_list[i].id, &v)) param_value[i].store((float)v);
        }
    }

    bool init_params() {
        build_params();
        return true;
    }

    // what the host set since the last block, as events at the start of it
    void add_param_events() {
        if (!any_param_dirty.exchange(false, std::memory_order_acquire)) return;
        const size_t n = param_count.load(std::memory_order_acquire);
        for (size_t i = 0; i < n; ++i) {
            if (!param_dirty[i].exchange(false)) continue;
            Event e;
            std::memset(&e, 0, sizeof(e));
            e.param.header.size = sizeof(clap_event_param_value_t);
            e.param.header.time = 0;
            e.param.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            e.param.header.type = CLAP_EVENT_PARAM_VALUE;
            e.param.header.flags = 0;
            e.param.param_id = param_ids[i];
            e.param.cookie = param_cookies[i];
            e.param.note_id = -1;
            e.param.port_index = -1;
            e.param.channel = -1;
            e.param.key = -1;
            e.param.value = param_pending[i].load();
            push_event(e);
        }
    }

    void list_controls(std::vector<HostActions::CtrlInfo>& out) {
        std::lock_guard<std::mutex> l(params_mtx);
        // the ones that can be automated first: the slots of ParamSlots are few
        for (int pass = 0; pass < 2; ++pass) {
            for (const Param& p : param_list) {
                if (p.automatable != (pass == 0)) continue;
                if (!(p.max > p.min)) continue;
                HostActions::CtrlInfo c;
                c.port = p.id;
                c.symbol = std::to_string(p.id);
                c.name = p.name.empty() ? c.symbol : p.name;
                c.group = p.module;
                c.min = (float)p.min;
                c.max = (float)p.max;
                c.def = (float)p.def;
                c.stepped = p.stepped;
                c.steps = p.stepped ? (uint32_t)std::llround(p.max - p.min) : 0;
                c.list = (p.flags & CLAP_PARAM_IS_ENUM) != 0;
                out.push_back(std::move(c));
            }
        }
    }

    // the value as the plugin shows it, main thread
    std::string param_text(uint32_t port, float v) {
        char buf[256] = {0};
        if (!params_ext || !params_ext->value_to_text ||
            !params_ext->value_to_text(plugin, port, v, buf, sizeof(buf))) return std::string();
        buf[255] = 0;
        return buf;
    }

    void set_control(uint32_t port, float v) {
        std::lock_guard<std::mutex> l(params_mtx);
        auto it = param_index.find(port);
        if (it == param_index.end()) return;
        const Param& p = param_list[it->second];
        if (p.stepped) v = std::round(v);
        v = std::min<float>(std::max<float>(v, (float)p.min), (float)p.max);
        param_value[it->second].store(v);
        param_pending[it->second].store(v);
        param_dirty[it->second].store(true);
        any_param_dirty.store(true, std::memory_order_release);
    }

    float get_control(uint32_t port) {
        std::lock_guard<std::mutex> l(params_mtx);
        auto it = param_index.find(port);
        return it == param_index.end() ? 0.0f : param_value[it->second].load();
    }

/****************************************************************
                    GUI
****************************************************************/

    // embed the GUI of the plugin (X11, no floating window) into a window
    void init_gui() {
        if (!window_factory || !plugin) return;
        const clap_plugin_gui_t* g = ext<clap_plugin_gui_t>(CLAP_EXT_GUI);
        if (!g || !g->is_api_supported || !g->create) return;
        if (!g->is_api_supported(plugin, CLAP_WINDOW_API_X11, false)) {
            fprintf(stderr, "ClapHost: \"%s\" has no embedded X11 GUI\n", plugin_name.c_str());
            return;
        }
        if (!g->create(plugin, CLAP_WINDOW_API_X11, false)) return;
        gui = g;
        gui_created = true;

        uint32_t w = 640, h = 480;
        if (!gui->get_size || !gui->get_size(plugin, &w, &h) || w == 0 || h == 0) { w = 640; h = 480; }
        can_resize = gui->can_resize && gui->can_resize(plugin);
        gui_w = w;
        gui_h = h;

        window = window_factory();
        if (!window || !window->create((int)w, (int)h, plugin_name)) { drop_gui(); return; }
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

        clap_window_t cw;
        std::memset(&cw, 0, sizeof(cw));
        cw.api = CLAP_WINDOW_API_X11;
        cw.x11 = window->native();
        if (!gui->set_parent || !gui->set_parent(plugin, &cw)) { drop_gui(); return; }
        if (can_resize && gui->set_size) gui->set_size(plugin, w, h);
        last_w = w;
        last_h = h;
        attach_params();
        has_gui.store(true);
        if (!start_hidden) show_gui();
    }

    // MIDI learn works without a MIDI input of the plugin too
    void init_midi_learn() {
        std::vector<HostActions::CtrlInfo> list;
        list_controls(list);
        midi_learn.set_params(list);
        if (list.empty() || !(note_in.empty())) return;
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
        if (!window || (!gui && !generic)) return;
        window->set_transient_for(actions_->owner());
        window->show();
        if (gui && gui->show) gui->show(plugin);
        shown.store(true);
        window->is_resizeable(can_resize);
    }

    void hide_gui() {
        if (!window || (!gui && !generic)) return;
        shown.store(false);                 // before the window reports that it was hidden
        if (gui && gui->hide) gui->hide(plugin);
        window->hide();
    }

    // the GUI half built: give it up and run without
    void drop_gui() {
        if (gui_created && gui && gui->destroy) gui->destroy(plugin);
        gui_created = false;
        gui = nullptr;
        if (window) { window->destroy(); window.reset(); }
        has_gui.store(false);
    }

    // the GUI goes before the plugin, the window after the GUI of the plugin
    void close_gui() {
        std::lock_guard<std::recursive_mutex> l(main_mtx);
        has_gui.store(false);
        if (gui && gui_created) {
            if (shown.load() && gui->hide) gui->hide(plugin);
            shown.store(false);
            if (gui->destroy) gui->destroy(plugin);
        }
        gui_created = false;
        gui = nullptr;
        if (window) { window->destroy(); window.reset(); }
        generic = false;
        std::lock_guard<std::mutex> io(io_mtx);
        timers.clear();
        fds.clear();
    }

    // what other threads asked for, in the thread of runUi()
    void service_gui() {
        if (!window || (!gui && !generic)) return;
        window->pump();
        if (user_hidden.exchange(false) && shown.load()) {
            // the user closed the window: the plugin is told, with exit on close it ends
            shown.store(false);
            if (gui && gui->hide) gui->hide(plugin);
            if (exit_on_close) request_shutdown();
        }
        const int want = want_visible.exchange(0);
        if (want == 1 && !shown.load()) show_gui();
        else if (want == 2 && shown.load()) hide_gui();

        if (request_resize.exchange(false)) {
            // the plugin wants another size, it knows about it (no set_size needed)
            const uint32_t w = req_w.load(), h = req_h.load();
            if (w && h && (w != last_w || h != last_h)) {
                last_w = w; last_h = h;
                window->resize((int)w, (int)h);
            }
        }
        if (user_resize.exchange(false)) {
            uint32_t w = user_w.load(), h = user_h.load();
            if (w != last_w || h != last_h) {
                if (can_resize && gui->adjust_size && gui->set_size) {
                    gui->adjust_size(plugin, &w, &h);
                    gui->set_size(plugin, w, h);
                    const bool adjusted = (w != user_w.load() || h != user_h.load());
                    last_w = w; last_h = h;
                    if (adjusted) window->resize((int)w, (int)h);
                } else {
                    window->resize((int)last_w, (int)last_h);     // the GUI has a fixed size
                }
            }
        }
    }

    // timers and file descriptors of the GUI of the plugin, in the main thread
    struct Timer { clap_id id; uint32_t period_ms; std::chrono::steady_clock::time_point next; };
    struct Fd { int fd; clap_posix_fd_flags_t flags; };

    void service_timers() {
        const auto* ts = ext<clap_plugin_timer_support_t>(CLAP_EXT_TIMER_SUPPORT);
        if (!ts || !ts->on_timer) return;
        std::vector<clap_id> due;
        {
            std::lock_guard<std::mutex> io(io_mtx);
            const auto now = std::chrono::steady_clock::now();
            for (Timer& t : timers) {
                if (now < t.next) continue;
                t.next = now + std::chrono::milliseconds(t.period_ms);
                due.push_back(t.id);
            }
        }
        for (clap_id id : due) ts->on_timer(plugin, id);   // a timer can end in here: not under the lock
    }

    void service_fds() {
        const auto* pf = ext<clap_plugin_posix_fd_support_t>(CLAP_EXT_POSIX_FD_SUPPORT);
        if (!pf || !pf->on_fd) return;
        std::vector<pollfd> p;
        {
            std::lock_guard<std::mutex> io(io_mtx);
            for (const Fd& f : fds) {
                short ev = 0;
                if (f.flags & CLAP_POSIX_FD_READ)  ev |= POLLIN;
                if (f.flags & CLAP_POSIX_FD_WRITE) ev |= POLLOUT;
                p.push_back({f.fd, ev, 0});
            }
        }
        if (p.empty() || poll(p.data(), p.size(), 0) <= 0) return;
        for (const pollfd& e : p) {
            clap_posix_fd_flags_t fl = 0;
            if (e.revents & POLLIN)  fl |= CLAP_POSIX_FD_READ;
            if (e.revents & POLLOUT) fl |= CLAP_POSIX_FD_WRITE;
            if (e.revents & (POLLERR | POLLHUP | POLLNVAL)) fl |= CLAP_POSIX_FD_ERROR;
            if (fl) pf->on_fd(plugin, e.fd, fl);
        }
    }

/****************************************************************
                    THE HOST SIDE OF CLAP
****************************************************************/

    static bool& audio_thread_flag() {
        static thread_local bool f = false;
        return f;
    }

    // is_audio_thread() is true while one of these lives in the calling thread
    struct AudioScope {
        AudioScope() { audio_thread_flag() = true; }
        ~AudioScope() { audio_thread_flag() = false; }
    };

    static ClapHost* self(const clap_host_t* h) { return static_cast<ClapHost*>(h->host_data); }

    static bool ct_is_main(const clap_host_t*) { return !audio_thread_flag(); }
    static bool ct_is_audio(const clap_host_t*) { return audio_thread_flag(); }
    static void lat_changed(const clap_host_t* h) { self(h)->latency_changed.store(true); }
    static void hp_rescan(const clap_host_t* h, clap_param_rescan_flags f) { self(h)->params_rescan.fetch_or((int)f); }
    static void params_clear(const clap_host_t*, clap_id, clap_param_clear_flags) {}
    static void params_flush(const clap_host_t*) {}
    static void state_dirty(const clap_host_t*) {}
    static uint32_t np_dialects(const clap_host_t*) { return CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_CLAP; }
    static void np_rescan(const clap_host_t*, uint32_t) {}
    static bool ap_rescan_supported(const clap_host_t*, uint32_t) { return false; }
    static void ap_rescan(const clap_host_t*, uint32_t) {}
    static void log_msg(const clap_host_t*, clap_log_severity sev, const char* msg) {
        if (sev >= CLAP_LOG_WARNING) fprintf(stderr, "CLAP plugin: %s\n", msg);
    }

    static const void* host_get_extension(const clap_host_t*, const char* id) {
        static const clap_host_thread_check_t thread_check { &ct_is_main, &ct_is_audio };
        static const clap_host_latency_t latency { &lat_changed };
        static const clap_host_params_t params { &hp_rescan, &params_clear, &params_flush };
        static const clap_host_state_t state { &state_dirty };
        static const clap_host_note_ports_t note_ports { &np_dialects, &np_rescan };
        static const clap_host_audio_ports_t audio_ports { &ap_rescan_supported, &ap_rescan };
        static const clap_host_log_t log { &log_msg };
        static const clap_host_gui_t gui { &gui_hints, &gui_req_resize, &gui_req_show, &gui_req_hide, &gui_closed };
        static const clap_host_timer_support_t timer { &ts_register, &ts_unregister };
        static const clap_host_posix_fd_support_t fd { &fd_register, &fd_modify, &fd_unregister };
        if (!id) return nullptr;
        if (!std::strcmp(id, CLAP_EXT_THREAD_CHECK)) return &thread_check;
        if (!std::strcmp(id, CLAP_EXT_LATENCY))      return &latency;
        if (!std::strcmp(id, CLAP_EXT_PARAMS))       return &params;
        if (!std::strcmp(id, CLAP_EXT_STATE))        return &state;
        if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS))   return &note_ports;
        if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS))  return &audio_ports;
        if (!std::strcmp(id, CLAP_EXT_LOG))          return &log;
        if (!std::strcmp(id, CLAP_EXT_GUI))          return &gui;
        if (!std::strcmp(id, CLAP_EXT_TIMER_SUPPORT)) return &timer;
        if (!std::strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT)) return &fd;
        return nullptr;
    }

    static void gui_hints(const clap_host_t*) {}
    static bool gui_req_resize(const clap_host_t* h, uint32_t w, uint32_t hh) {
        ClapHost* s = self(h);
        if (!s->has_gui.load() || !w || !hh) return false;
        s->req_w.store(w);
        s->req_h.store(hh);
        s->request_resize.store(true);
        return true;
    }
    static bool gui_req_show(const clap_host_t* h) { self(h)->want_visible.store(1); return true; }
    static bool gui_req_hide(const clap_host_t* h) { self(h)->want_visible.store(2); return true; }
    static void gui_closed(const clap_host_t* h, bool) { self(h)->want_visible.store(2); }

    static bool ts_register(const clap_host_t* h, uint32_t period, clap_id* id) {
        ClapHost* s = self(h);
        std::lock_guard<std::mutex> l(s->io_mtx);
        if (period < 1) period = 16;
        Timer t{ s->next_timer_id++, period, std::chrono::steady_clock::now() };
        if (id) *id = t.id;
        s->timers.push_back(t);
        return true;
    }
    static bool ts_unregister(const clap_host_t* h, clap_id id) {
        ClapHost* s = self(h);
        std::lock_guard<std::mutex> l(s->io_mtx);
        const auto n = s->timers.size();
        s->timers.erase(std::remove_if(s->timers.begin(), s->timers.end(),
                        [id](const Timer& t) { return t.id == id; }), s->timers.end());
        return s->timers.size() != n;
    }
    static bool fd_register(const clap_host_t* h, int fd, clap_posix_fd_flags_t fl) {
        ClapHost* s = self(h);
        std::lock_guard<std::mutex> l(s->io_mtx);
        s->fds.push_back({fd, fl});
        return true;
    }
    static bool fd_modify(const clap_host_t* h, int fd, clap_posix_fd_flags_t fl) {
        ClapHost* s = self(h);
        std::lock_guard<std::mutex> l(s->io_mtx);
        for (Fd& f : s->fds)
            if (f.fd == fd) { f.flags = fl; return true; }
        return false;
    }
    static bool fd_unregister(const clap_host_t* h, int fd) {
        ClapHost* s = self(h);
        std::lock_guard<std::mutex> l(s->io_mtx);
        const auto n = s->fds.size();
        s->fds.erase(std::remove_if(s->fds.begin(), s->fds.end(),
                     [fd](const Fd& f) { return f.fd == fd; }), s->fds.end());
        return s->fds.size() != n;
    }

    static void host_request_restart(const clap_host_t*) {}
    static void host_request_process(const clap_host_t*) {}
    static void host_request_callback(const clap_host_t* h) { self(h)->callback_requested.store(true); }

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
        e.format = "clap";
        e.list_controls = [this](std::vector<HostActions::CtrlInfo>& out) { list_controls(out); };
        e.set_control = [this](uint32_t port, float v) { set_control(port, v); };
        e.get_control = [this](uint32_t port) { return get_control(port); };
        e.path = plugin_path;
        e.state_unlocked = true;
        // state calls belong to the main thread of CLAP. alive: the host can be
        // gone before the queued call runs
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
        actions_->remove(action_name);   // waits for a running call
        action_name.clear();
    }

    std::unique_ptr<IDspEngine> engine;
    HostActions* actions_ = &HostActions::global();

    clap_host_t host_{};
    void* lib = nullptr;
    const clap_plugin_entry_t* entry = nullptr;
    bool own_entry = true;                  // false: loaded before, not ours to deinit
    const clap_plugin_factory_t* factory = nullptr;
    const clap_plugin_descriptor_t* desc = nullptr;
    const clap_plugin_t* plugin = nullptr;

    std::string plugin_id, plugin_name, plugin_path, action_name;
    uint32_t max_frames = MAX_BLOCK_LENGTH;
    bool activated = false;
    bool processing = false;        // start_processing was called (audio thread)

    std::vector<AudioPort> audio_in, audio_out;
    std::vector<NotePort> note_in, note_out;
    std::vector<clap_audio_buffer_t> in_bufs, out_bufs;
    std::vector<std::vector<float*>> in_ptrs, out_ptrs;
    std::vector<std::vector<float>> scratch;
    std::vector<Event> events;
    uint32_t event_count = 0;
    uint32_t cur_nframes = 0;

    std::atomic<bool> run{false};
    std::atomic<bool> is_down{false};
    std::atomic<bool> closed{false};
    std::atomic<bool> shutdown{false};
    std::atomic<bool> shutdown_requested{false};
    std::atomic<bool> callback_requested{false};
    std::atomic<bool> latency_changed{false};

    // the parameters; the tables below are made once, the audio thread reads them without a lock
    const clap_plugin_params_t* params_ext = nullptr;
    std::mutex params_mtx;                  // the list and set_control/get_control of the other threads
    std::vector<Param> param_list;
    bool params_built = false;
    std::vector<clap_id> param_ids;
    std::vector<void*> param_cookies;
    std::unordered_map<clap_id, uint32_t> param_index;
    std::unique_ptr<std::atomic<float>[]> param_value;     // the value now: set by the host or told by the plugin
    std::unique_ptr<std::atomic<float>[]> param_pending;   // what the host set, for the next block
    std::unique_ptr<std::atomic<bool>[]> param_dirty;
    std::atomic<bool> any_param_dirty{false};
    std::atomic<size_t> param_count{0};
    std::atomic<int> params_rescan{0};

    // the GUI
    std::function<std::unique_ptr<IHostWindow>()> window_factory;
    MainThreadRunner runner_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::unique_ptr<IHostWindow> window;
    const clap_plugin_gui_t* gui = nullptr;
    bool gui_created = false;
    bool can_resize = false;
    uint32_t gui_w = 0, gui_h = 0;          // the size the GUI was created with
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

    std::recursive_mutex main_mtx;          // the calls into the plugin of the main thread
    std::mutex io_mtx;                      // timers and fds
    std::vector<Timer> timers;
    std::vector<Fd> fds;
    clap_id next_timer_id = 1;
};
