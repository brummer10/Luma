/*
 * LumaPlugin.cc
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

/****************************************************************
    LumaPlugin.cc - Luma as a VST3 / CLAP plugin (through THAP).

        The plugin is the whole rack: the internal graph, run by the
        host (PluginDriver) with two audio channels and midi in and
        out, and the patchbay as the GUI, embedded in the window of
        the host. What the user loads, connects and sets is the state
        of the plugin: a Luma session as one block of bytes.

        The wrapper of THAP (CLAPWrapper.cpp, VST3Wrapper.cpp) has to
        be included before this file, see clap/LumaClap.cpp.
****************************************************************/

#include "PluginAPI.h"

#if defined(VST3IPLUG)
#include "travesty/base.h"          // V3_ID() / v3_tuid
#elif defined(CLAPIPLUG)
#include "clap/plugin-features.h"   // CLAP_PLUGIN_FEATURE_*
#endif

#include "LumaApp.h"
#include "ParamSlots.h"
#include "PluginDriver.hpp"
#include "PluginState.h"

#include <poll.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <unistd.h>

class LumaClient : public IPluginClient {
public:
    LumaClient() : app_(std::make_unique<LumaApp>()) {
        app_->standalone = false;               // the host ends the plugin
        app_->hide_plugin_guis = true;          // the host has the focus, the plugins open when asked
        app_->gui = false;
        app_->patchbay.set_main_window(true);   // nobody closes it, Esc does not hide it
        char tmpl[] = "/tmp/luma-plugin-XXXXXX";
        if (const char* d = mkdtemp(tmpl)) work_ = d;
        // The knobs of the plugins in the rack are the parameters of the host (a fixed
        // pool, all hidden until plugins are loaded, see ParamSlots.h). The host reads the
        // list once, so it is made here.
        slots_ = std::make_unique<ParamSlots>(params_, app_->actions,
                                              [this]() { notifyParametersChanged(); });
        startEngine(48000);
    }

    ~LumaClient() override {
        slots_.reset();                 // its thread works with the plugins
        quitGui();
        stopEngine();
        stopX();
        std::error_code ec;
        if (!work_.empty()) std::filesystem::remove_all(work_, ec);
    }

    /************************************************************
        engine
    ************************************************************/

    void initEngine(uint32_t sampleRate, int32_t, int32_t) override {
        if (sampleRate == sr_ && graph_) return;
        restartEngine(sampleRate);
    }

    void selectVariant(int) override {}

    uint32_t getLatencySamples() const override { return graph_ ? graph_->latency() : 0; }

    // the transport of the DAW, handed on to the plugins in the rack
    void setTransport(const TransportInfo& info) override {
        if (!driver_) return;
        HostTransport t;
        t.playing = info.valid && info.playing;
        if (info.hasTempo && info.tempo > 0.0) t.tempo = info.tempo;
        if (info.hasTimeSig && info.numerator > 0 && info.denominator > 0) {
            t.numerator = info.numerator;
            t.denominator = info.denominator;
        }
        if (info.valid && info.hasPosition) {
            t.has_position = true;
            t.position = info.position;
            t.frame = static_cast<int64_t>(info.position * 60.0 / t.tempo * driver_->sample_rate());
        }
        driver_->set_transport(t);
    }

    void process(uint32_t nframes, float* const* inputs, uint32_t numInputs,
                 float* const* outputs, uint32_t numOutputs) override {
        showLayout();
        if (driver_) {
            driver_->run(nframes, inputs, numInputs, outputs, numOutputs);
            return;
        }
        for (uint32_t c = 0; c < numOutputs; ++c) {       // no engine: the signal passes
            if (c < numInputs) { if (inputs[c] != outputs[c]) std::memcpy(outputs[c], inputs[c], nframes * sizeof(float)); }
            else std::memset(outputs[c], 0, nframes * sizeof(float));
        }
    }

    void processMidiIn(const MidiEvent* events, uint32_t numEvents) override {
        if (!driver_) return;
        FixedMidiBuffer& b = driver_->midi_in();
        b.clear();
        for (uint32_t i = 0; i < numEvents; ++i)
            b.write_event(events[i].sampleOffset, events[i].data, events[i].size);
    }

    uint32_t processMidiOut(MidiEvent* outEvents, uint32_t maxEvents) override {
        if (!driver_) return 0;
        FixedMidiBuffer& b = driver_->midi_out();
        uint32_t n = 0;
        DspMidiEvent ev;
        for (uint32_t i = 0; n < maxEvents && b.get_event(i, ev); ++i) {
            MidiEvent& o = outEvents[n++];
            o.sampleOffset = ev.frame;
            o.size = (uint8_t)(ev.size > 3 ? 3 : ev.size);
            std::memset(o.data, 0, sizeof(o.data));
            std::memcpy(o.data, ev.data, o.size);
        }
        return n;
    }

    /************************************************************
        parameters: the knobs of the plugins, see ParamSlots.h
    ************************************************************/

    Params& params() override { return params_; }

    // the host set a parameter, audio thread: ParamSlots hands it to the plugin
    void onParameterChanged(int id, double value) override {
        if (slots_) slots_->parameter_changed(id, value);
    }

    /************************************************************
        state: a session
    ************************************************************/

    void readState(const std::string& state) override {
        if (state.empty()) return;
        std::lock_guard<std::mutex> lock(state_mtx_);
        if (!graph_) return;
        std::error_code ec;
        std::filesystem::path dir = std::filesystem::path(work_) / ("load-" + std::to_string(++counter_));
        std::string err;
        if (!pluginstate::unpack(state, dir, err)) {
            fprintf(stderr, "Luma: can't read the state: %s\n", err.c_str());
            return;
        }
        slots_->load(dir);      // which knob had which slot, before the plugins come
        ensureX();      // the GUIs of the plugins need the display, when there is one
        // what was connected is replaced by the connections of the session
        if (IPatchbayModel* m = app_->patchbay.ensure_model()) {
            for (auto& l : m->snapshot().links) m->disconnect(l.out, l.in);
        }
        app_->session_load_from(dir.string(), nullptr);
        app_->session.forget_path();
        // the plugins may keep files of the session open (a sound font, an IR)
        // until they are closed, the directories of older loads can go
        for (auto& e : std::filesystem::directory_iterator(work_, ec))
            if (e.path() != dir && e.path().filename().string().rfind("load-", 0) == 0)
                std::filesystem::remove_all(e.path(), ec);
    }

    void saveState(std::string* state) override {
        std::lock_guard<std::mutex> lock(state_mtx_);
        state->clear();
        if (!graph_) return;
        std::error_code ec;
        std::filesystem::path dir = std::filesystem::path(work_) / ("save-" + std::to_string(++counter_));
        std::string err;
        if (!app_->session.save(dir.string(), err)) {
            fprintf(stderr, "Luma: can't save the state: %s\n", err.c_str());
            return;
        }
        app_->session.forget_path();
        slots_->save(dir);              // which knob has which slot, goes with the state
        if (!pluginstate::pack(dir, *state, err)) {
            fprintf(stderr, "Luma: can't pack the state: %s\n", err.c_str());
            state->clear();
        }
        std::filesystem::remove_all(dir, ec);
    }

    /************************************************************
        GUI: the patchbay, embedded in the window of the host
    ************************************************************/

    // a window of its own, the host shows it, or puts it into its window first
    void startGui() override {
        if (ensureX()) app_->patchbay.prepare(&xapp_);
    }

    void startGui(WindowHandle parent) override { openGui((unsigned long)(uintptr_t)parent); }

    void showGui() override {
        if (!x_ready_) return;
        showLayout();
        app_->patchbay.show(&xapp_);
        restore_pending_.store(true);
    }

    // the plugin GUIs go with the patchbay, the plugins keep running
    void hideGui() override {
        restore_pending_.store(false);
        app_->patchbay.hide();
        app_->actions.hide_uis();
    }

    // The host takes the window away: the child window must not be destroyed
    // with it.
    void quitGui() override {
        restore_pending_.store(false);
        app_->actions.hide_uis();
        if (!app_->patchbay.widget()) return;
        app_->patchbay.hide();
        app_->patchbay.reparent(0);
    }

    void setParent(WindowHandle parent) override {
        app_->patchbay.reparent((unsigned long)(uintptr_t)parent);
    }

    void getGuiSize(int& width, int& height) const override {
        app_->patchbay.window_size(width, height);
    }

    bool resizeGui(int width, int height) override {
        return app_->patchbay.resize_window(width, height);
    }

private:
    std::unique_ptr<LumaApp> app_;
    std::shared_ptr<InternalGraph> graph_;
    PluginDriver* driver_ = nullptr;        // owned by the graph
    uint32_t sr_ = 0;
    Params params_;
    std::unique_ptr<ParamSlots> slots_;     // after params_ and app_: it works with both

    std::string work_;                      // where the sessions are unpacked and packed
    unsigned counter_ = 0;
    std::mutex state_mtx_;

    Xputty xapp_;
    bool x_ready_ = false;
    Widget_t* anchor_ = nullptr;
    std::thread x_thread_;
    std::atomic<bool> x_run_{false};
    std::atomic<bool> restore_pending_{false};  // plugin GUIs come back when the patchbay is on the screen

    /************************************************************
        the engine
    ************************************************************/

    // the patchbay shows the channels of the layout the host has picked
    void showLayout() {
#if defined(VST3IPLUG)
        if (!graph_) return;
        const ChannelLayout& l = channelLayout;             // 0/0: the default
        graph_->set_shown_channels(l.inputs ? l.inputs : 2, l.outputs ? l.outputs : 2);
#endif
    }

    void connectDefaults() {
        // an empty rack passes the signal
        graph_->connect("system:capture_1", "system:playback_1");
        graph_->connect("system:capture_2", "system:playback_2");
        graph_->connect("system:midi_capture_1", "system:midi_playback_1");
    }

    bool startEngine(uint32_t sr) {
        auto drv = std::make_unique<PluginDriver>(sr, 4096);
        PluginDriver* d = drv.get();
        const bool first = !graph_;
        if (first) {
            graph_ = std::make_shared<InternalGraph>();
            graph_->on_latency = [this]() { notifyLatencyChanged(); };    // the host reads it again
        }
        // The graph of the VST3 has all four channels, whatever layout the host has
        // picked: PluginDriver feeds the missing inputs with silence and drops the
        // extra outputs. So a change of layout keeps the rack and its connections.
#if defined(VST3IPLUG)
        const int channels = 4;
#else
        const int channels = 2;
#endif
        if (!graph_->start(std::move(drv), "luma", channels, channels)) {
            fprintf(stderr, "Luma: can't start the engine\n");
            if (first) graph_.reset();
            return false;
        }
        driver_ = d;
        sr_ = sr;
        showLayout();
        if (first) app_->attach(x_ready_ ? &xapp_ : nullptr, graph_);
        connectDefaults();
        return true;
    }

    // all plugins are closed, the graph is stopped
    void stopEngine() {
        if (!graph_) return;
        driver_ = nullptr;      // the host may still call process(): it passes the signal
        app_->actions.close_all();
        app_->actions.wait_empty(10000);
        app_->patchbay.shutdown();
        app_->mh.shutdown_all();
        graph_->stop();
        graph_.reset();
        app_->graph.reset();
    }

    // The sample rate changed (the host activates the plugin again): the plugins
    // are made for it, so the rack is loaded again with the new one.
    void restartEngine(uint32_t sr) {
        std::string blob;
        saveState(&blob);
        if (graph_) {
            driver_ = nullptr;
            app_->actions.close_all();
            app_->actions.wait_empty(10000);
            graph_->stop();
        }
        if (!startEngine(sr)) return;
        if (!blob.empty()) readState(blob);
    }

    /************************************************************
        the display
    ************************************************************/

    static void initThreadsOnce() {
        static std::once_flag f;
        std::call_once(f, [] { XInitThreads(); });
    }

    // libxputty for this instance, when there is a display
    bool ensureX() {
        if (x_ready_) return true;
        initThreadsOnce();
        // main_init() aborts when there is no display: look first
        Display* probe = XOpenDisplay(nullptr);
        if (!probe) return false;
        XCloseDisplay(probe);
        usleep(5000);           // an X server that is quick to close and open again
        main_init(&xapp_);
        // the first window of the application: libxputty needs one, and it is the
        // one that is never shown
        anchor_ = create_window(&xapp_, DefaultRootWindow(xapp_.dpy), 0, 0, 10, 10);
        x_ready_ = true;
        app_->app = &xapp_;
        app_->gui = true;
        x_run_.store(true);
        x_thread_ = std::thread([this] {
            struct pollfd p;
            p.fd = ConnectionNumber(xapp_.dpy);
            p.events = POLLIN;
            int restore_wait = 0;
            while (x_run_.load()) {
                poll(&p, 1, 15);
                run_embedded(&xapp_);
                // The host maps its window after it has asked for ours: the GUIs
                // of the plugins have to wait until the patchbay is there, to get
                // above it. Not longer than about 3 seconds.
                if (restore_pending_.load()) {
                    if (app_->patchbay.toplevel_xid() || ++restore_wait >= 200) {
                        restore_pending_.store(false);
                        restore_wait = 0;
                        app_->actions.restore_uis();
                    }
                }
            }
        });
        return true;
    }

    void stopX() {
        if (!x_ready_) return;
        x_run_.store(false);
        if (x_thread_.joinable()) x_thread_.join();
        main_quit(&xapp_);
        x_ready_ = false;
        anchor_ = nullptr;
    }

    // embedded: the window of the host is the parent, and the GUI is shown
    void openGui(unsigned long parent) {
        if (!ensureX()) return;
        if (!app_->patchbay.widget()) {
            if (parent) app_->patchbay.set_embedded(parent);
        } else if (parent) {
            app_->patchbay.reparent(parent);
        }
        app_->patchbay.show(&xapp_);
        restore_pending_.store(true);
    }
};

/****************************************************************
    the descriptor
****************************************************************/

static PluginDescriptor buildDescriptor() {
    PluginDescriptor d{};
    d.vendor = "brummer";
    d.url    = "https://github.com/brummer10/Luma";
    d.email  = "mailto:brummer-@web.de";

#if defined(VST3IPLUG)
    d.vst3Category      = "Audio Module Class";
    d.vst3SubCategories = "Fx";
    d.vst3SdkVersion    = "VST 3.7.9";
#elif defined(CLAPIPLUG)
    static const char* kClapFeatures[] = { CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, NULL };
    d.clapFeature = kClapFeatures;      // must be static
#endif

    d.version = "0.3.0";
    d.numInputChannels  = 2;
    d.numOutputChannels = 2;
#if defined(VST3IPLUG)
    d.channelLayouts = { {2, 4}, {4, 2}, {4, 4} };
#endif
    d.wantsMidiInput  = true;
    d.wantsMidiOutput = true;

    PluginVariantInfo v{};
    v.id          = "com.brummer.Luma";
    v.name        = "Luma";
    v.description = "LV2 plugin rack with a patchbay";

#if defined(VST3IPLUG)
    {
        // "LumaLV2HostRack01": the 16 bytes of the class id, never change them
        const char id[16] = {'L','u','m','a','L','V','2','H','o','s','t','R','a','c','k','1'};
        std::memcpy(v.vst3Uid, id, sizeof(v.vst3Uid));
    }
#endif

    d.variants = { v };
    return d;
}

const PluginDescriptor& getPluginDescriptor() {
    static const PluginDescriptor d = buildDescriptor();
    return d;
}

IPluginClient* createPluginInstance(int /*variantIndex*/) {
    return new LumaClient();
}
