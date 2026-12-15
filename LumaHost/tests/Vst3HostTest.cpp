/*
 * Vst3HostTest.cpp - Vst3Host with the test plugin and an engine that the test
 * drives by hand: ports, audio, MIDI, parameters, state, messages, shutdown.
 *
 *   mkdir -p /tmp/vst3t/Test.vst3/Contents/x86_64-linux
 *   g++ -std=c++17 -shared -fPIC -ITHAP/vst3 LumaHost/tests/Vst3TestPlugin.cpp \
 *       -o /tmp/vst3t/Test.vst3/Contents/x86_64-linux/Test.so
 *   g++ -std=c++17 -O1 -g -Wall -Wextra -pthread -ITHAP/vst3 -ILumaHost -ILumaHost/Vst3Host \
 *       -ILumaHost/InterFaces -ILumaHost/Engines -ILumaHost/tests LumaHost/tests/Vst3HostTest.cpp \
 *       -o /tmp/vst3_host_test -ldl && /tmp/vst3_host_test /tmp/vst3t/Test.vst3
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "Vst3Host.hpp"
#include "TestEngine.hpp"
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>
#include <unistd.h>

static int failed = 0;
static int view_removed_when_window_died = -1;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failed; } } while (0)

static std::string module_path;

static void* sym(const char* name) {
    void* l = dlopen(module_path.c_str(), RTLD_LAZY | RTLD_NOLOAD);
    return l ? dlsym(l, name) : nullptr;
}
static int& ivar(const char* n) { return *static_cast<int*>(sym(n)); }
static double& dvar(const char* n) { return *static_cast<double*>(sym(n)); }

static const HostActions::PluginControls* find_controls(const std::vector<HostActions::PluginControls>& all,
                                                        const std::string& name) {
    for (auto& c : all) if (c.name == name) return &c;
    return nullptr;
}

// a window without a toolkit: records what the host does with it
struct FakeWindow : IHostWindow {
    bool resizable = false;                          // what the host told: the GUI can be resized
    bool created = false, shown = false;
    int w = 0, h = 0;
    std::vector<std::pair<int, int>> resizes;
    unsigned long transient = ~0ul;
    UiGeometry start_geo;
    bool has_start = false;
    std::function<void(int, int)> resize_cb;
    std::function<void()> hidden_cb;
    bool* destroyed_out = nullptr;
    int* removed_counter = nullptr;
    bool create(int cw, int ch, const std::string&) override { created = true; w = cw; h = ch; return true; }
    unsigned long native() override { return 0xBEEF; }
    void resize(int nw, int nh) override { w = nw; h = nh; resizes.push_back({nw, nh}); }
    void is_resizeable(bool v) override { resizable = v; }
    void show() override { shown = true; }
    void hide() override { shown = false; }
    bool visible() const override { return shown; }
    void set_title(const std::string&) override {}
    void set_transient_for(unsigned long o) override { transient = o; }
    void set_start_geometry(const UiGeometry& g) override { start_geo = g; has_start = true; }
    bool get_geometry(UiGeometry& g) const override { g.x = 11; g.y = 22; g.w = w; g.h = h; return true; }
    void set_resize_callback(std::function<void(int, int)> cb) override { resize_cb = std::move(cb); }
    void set_hidden_callback(std::function<void()> cb) override { hidden_cb = std::move(cb); }
    void destroy() override {
        if (destroyed_out) *destroyed_out = true;
        if (removed_counter) view_removed_when_window_died = *removed_counter;
    }
};

// call runUi() for a while: the run loop and the requests are served there
static void run_ui(Vst3Host& h, int ms) {
    for (int t = 0; t < ms; t += 5) { h.runUi(); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
}

struct Loaded {
    std::unique_ptr<Vst3Host> host = std::make_unique<Vst3Host>();
    TestEngine* e = nullptr;
    PluginRef ref;
    bool load(const std::string& id, const std::string& bundle, bool alias = false) {
        auto eng = std::make_unique<TestEngine>();
        e = eng.get();
        e->alias = alias;
        host->set_engine(std::move(eng));
        ref.format = PluginFormat::VST3;
        ref.id = id;
        ref.path = bundle;
        return host->load(ref);
    }
};

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: %s Test.vst3\n", argv[0]); return 2; }
    const std::string bundle = argv[1];
    module_path = Vst3Scanner::module_file(bundle);
    const std::string SINGLE = "5453544741494E310000000000000001";
    const std::string SPLIT  = "5453544741494E320000000000000002";
    const uint32_t N = 256;

    // ---- the plugin with the controller in the component ----
    {
        Loaded L;
        CHECK(L.load(SINGLE, bundle));
        TestEngine* e = L.e;
        Vst3Host& h = *L.host;
        CHECK(h.format() == PluginFormat::VST3);
        CHECK(e->name == "Test Gain");
        // the main bus and the aux bus (a sidechain, mono): the host activates both
        CHECK(e->audio_in.size() == 3 && e->audio_in.count("in_L") && e->audio_in.count("in_R"));
        CHECK(e->audio_in.count("in_Sidechain"));
        CHECK(e->audio_out.size() == 2 && e->audio_out.count("out_L") && e->audio_out.count("out_R"));
        CHECK(e->midi_in.count("midi_in") && e->midi_out.count("midi_out"));
        CHECK(e->latency == 64);
        CHECK(ivar("test_max_block") == 8192 && dvar("test_sample_rate") == 48000.0);
        CHECK(ivar("test_active_buses_in") == 2);
        CHECK(h.initUi());
        h.setRun();
        CHECK(e->active);

        // audio: gain 0.5
        for (uint32_t i = 0; i < N; ++i) { e->audio_in["in_L"]->buf[i] = 1.0f; e->audio_in["in_R"]->buf[i] = -0.5f; }
        e->run(N);
        CHECK(ivar("test_process_calls") == 1 && ivar("test_set_processing_on") == 1);
        CHECK(std::fabs(e->audio_out["out_L"]->buf[0] - 0.5f) < 1e-6f);
        CHECK(std::fabs(e->audio_out["out_R"]->buf[N - 1] + 0.25f) < 1e-6f);

        // the parameters: the hidden and the read only one are not offered
        auto& ha = HostActions::global();
        auto all = ha.controls();
        const auto* pc = find_controls(all, "Test Gain");
        CHECK(pc != nullptr);
        if (pc) {
            CHECK(pc->controls.size() == 2);
            if (pc->controls.size() == 2) {
                const auto& g = pc->controls[0];
                CHECK(g.port == 100 && g.symbol == "100" && g.name == "Gain" && !g.stepped);
                CHECK(g.min == 0.0f && g.max == 1.0f && g.def == 0.5f);
                const auto& m = pc->controls[1];
                CHECK(m.port == 101 && m.name == "Mode" && m.stepped);
            }
        }
        CHECK(ha.get_control("Test Gain", 100, -1.0f) == 0.5f);
        CHECK(ha.get_control("Test Gain", 4711, -1.0f) == 0.0f);

        // set: the processor gets it with the next block, the controller in runUi()
        const int ctl0 = ivar("test_controller_gain_set");
        ha.set_control("Test Gain", 100, 0.8f);
        CHECK(std::fabs(ha.get_control("Test Gain", 100) - 0.8f) < 1e-6f);
        e->run(N);
        CHECK(std::fabs(e->audio_out["out_L"]->buf[0] - 0.8f) < 1e-6f);
        h.runUi();
        CHECK(ivar("test_controller_gain_set") == ctl0 + 1);
        h.runUi();
        CHECK(ivar("test_controller_gain_set") == ctl0 + 1);          // once

        // range and steps
        ha.set_control("Test Gain", 100, 5.0f);
        CHECK(ha.get_control("Test Gain", 100) == 1.0f);
        ha.set_control("Test Gain", 101, 0.4f);                       // 3 steps: 0, 1/3, 2/3, 1
        CHECK(std::fabs(ha.get_control("Test Gain", 101) - 1.0f / 3.0f) < 1e-6f);
        e->run(N);
        CHECK(std::fabs(dvar("test_mode") - 1.0 / 3.0) < 1e-6);

        // the user moves the knob in the GUI of the plugin
        typedef void (*Edit)(double);
        ((Edit)sym("test_gui_perform_edit"))(0.25);
        CHECK(std::fabs(ha.get_control("Test Gain", 100) - 0.25f) < 1e-6f);   // the handler told the host
        e->run(N);
        CHECK(std::fabs(e->audio_out["out_L"]->buf[0] - 0.25f) < 1e-6f);
        CHECK(std::fabs(ha.get_control("Test Gain", 100) - 0.25f) < 1e-6f);   // and the output parameters

        // notes through the plugin and back out, a CC and a pitch bend by the MIDI mapping
        dvar("test_gain") = 0.5;
        ha.set_control("Test Gain", 100, 0.5f);
        e->run(N);
        auto& min = e->midi_in["midi_in"]->mb;
        min.ev.push_back({10, {0x90, 60, 100}});
        min.ev.push_back({20, {0x80, 60, 0}});
        min.ev.push_back({30, {0xB0, 7, 127}});          // CC 7 -> Gain
        min.ev.push_back({40, {0xE0, 0x00, 0x7F}});      // pitch bend up -> Mode
        e->run(N);
        CHECK(ivar("test_note_ons") == 1 && ivar("test_note_offs") == 1);
        auto& mout = e->midi_out["midi_out"]->mb;
        CHECK(mout.ev.size() == 2);
        if (mout.ev.size() == 2) {
            CHECK(mout.ev[0].frame == 10 && mout.ev[0].data[0] == 0x90 && mout.ev[0].data[1] == 60);
            CHECK(mout.ev[0].data[2] == 100);
            CHECK(mout.ev[1].frame == 20 && mout.ev[1].data[0] == 0x80);
        }
        CHECK(std::fabs(dvar("test_gain") - 1.0) < 1e-6);           // CC 127 -> 1.0
        CHECK(dvar("test_mode") > 0.99);
        min.ev.clear();
        e->run(N);
        CHECK(mout.ev.empty());                                      // the output is cleared in every block

        // the plugin tells that its values changed
        dvar("test_gain") = 0.9;
        typedef void (*Restart)();
        ((Restart)sym("test_restart_values"))();
        CHECK(std::fabs(ha.get_control("Test Gain", 100) - 1.0f) < 1e-6f);   // not yet read
        h.runUi();
        CHECK(std::fabs(ha.get_control("Test Gain", 100) - 0.9f) < 1e-6f);

        // a block larger than the plugin was told: silence, no call
        const int calls = ivar("test_process_calls");
        e->run(10000);
        CHECK(ivar("test_process_calls") == calls);

        // the state: the processor
        const std::string dir = "/tmp/vst3t/state_single";
        dvar("test_gain") = 0.3; dvar("test_mode") = 0.6;
        CHECK(h.save_state(dir));
        dvar("test_gain") = 0.0; dvar("test_mode") = 0.0;
        CHECK(h.restore_state(dir));
        CHECK(std::fabs(dvar("test_gain") - 0.3) < 1e-12 && std::fabs(dvar("test_mode") - 0.6) < 1e-12);
        CHECK(std::fabs(ha.get_control("Test Gain", 100) - 0.3f) < 1e-6f);   // the values are read again

        // the instance ends itself from runUi()
        CHECK(!h.isDown());
        h.request_shutdown();
        h.runUi();
        CHECK(h.isDown() && e->closed && !e->active);
        CHECK(ivar("test_set_processing_off") >= 1);
        h.closeHost();                                               // again: no harm
    }

    // ---- the controller is a class of its own, the two talk by a message ----
    {
        Loaded L;
        CHECK(L.load(SPLIT, bundle));
        CHECK(ivar("test_messages") >= 1 && ivar("test_message_value") == 42);
        CHECK(L.host->initUi());
        L.host->setRun();
        auto all = HostActions::global().controls();
        const auto* pc = find_controls(all, "Test Gain Split");
        CHECK(pc && pc->controls.size() == 2);
        // the controller has its own state
        const int loaded0 = ivar("test_ctrl_state_loaded");
        CHECK(L.host->save_state("/tmp/vst3t/state_split"));
        CHECK(L.host->restore_state("/tmp/vst3t/state_split"));
        CHECK(ivar("test_ctrl_state_loaded") == loaded0 + 1);
        L.host->closeHost();
    }

    // ---- the GUI: embedded into a window, run loop, resizing, show/hide ----
    {
        Loaded L;
        FakeWindow* fw = nullptr;
        bool window_destroyed = false;
        L.host->set_window_factory([&]() {
            auto w = std::make_unique<FakeWindow>();
            fw = w.get();
            w->destroyed_out = &window_destroyed;
            w->removed_counter = &ivar("test_view_removed");
            return w;
        });
        const int attached0 = ivar("test_view_attached"), removed0 = ivar("test_view_removed");
        const int ticks0 = ivar("test_timer_ticks"), onsize0 = ivar("test_view_on_size_calls");
        CHECK(L.load(SINGLE, bundle));
        Vst3Host& h = *L.host;
        CHECK(h.is_nogui());                                  // not before initUi()
        CHECK(h.initUi());
        h.setRun();
        CHECK(fw && fw->created && !h.is_nogui());
        CHECK(fw->w == 320 && fw->h == 200);                  // the size the view gave
        CHECK(fw->resizable);                                 // the view can resize: the window may be resized
        CHECK(ivar("test_view_attached") == attached0 + 1);
        CHECK(*(unsigned long*)sym("test_view_parent") == 0xBEEF);
        CHECK(ivar("test_view_frame_set") >= 1);              // the frame was set before the view was attached
        CHECK(fw->shown && fw->transient != ~0ul);
        auto& ha = HostActions::global();
        CHECK(ha.ui_state("Test Gain") == 1);
        int gx, gy, gw, gh;
        CHECK(ha.ui_geometry("Test Gain", gx, gy, gw, gh) && gx == 11 && gy == 22 && gw == 320);

        // the run loop: the timer (20 ms), on the third tick the view wants a bigger GUI
        run_ui(h, 400);
        CHECK(ivar("test_timer_ticks") >= ticks0 + 3);
        CHECK(ivar("test_resize_accepted") == 1);
        CHECK(!fw->resizes.empty() && fw->resizes.back() == std::make_pair(500, 400));
        CHECK(ivar("test_view_w") == 500 && ivar("test_view_h") == 400);   // the view was told

        // a file descriptor of the view
        const int fds0 = ivar("test_fd_events");
        CHECK(ivar("test_view_fd_write_end") >= 0 && write(ivar("test_view_fd_write_end"), "x", 1) == 1);
        run_ui(h, 40);
        CHECK(ivar("test_fd_events") == fds0 + 1);

        // the user resizes the window: the view rounds it, the window follows
        fw->resize_cb(453, 377);
        run_ui(h, 20);
        CHECK(ivar("test_view_w") == 450 && ivar("test_view_h") == 370);
        CHECK(fw->resizes.back() == std::make_pair(450, 370));
        const int sizes1 = ivar("test_view_on_size_calls");
        fw->resize_cb(450, 370);                              // the same again: no echo
        run_ui(h, 20);
        CHECK(ivar("test_view_on_size_calls") == sizes1);
        CHECK(ivar("test_view_on_size_calls") > onsize0);

        // hide and show through the host actions (patchbay)
        ha.toggle_ui("Test Gain");
        run_ui(h, 20);
        CHECK(!fw->shown && ha.ui_state("Test Gain") == 0);
        ha.toggle_ui("Test Gain");
        run_ui(h, 20);
        CHECK(fw->shown && ha.ui_state("Test Gain") == 1);

        // the user closes the window: the instance runs on; with exit on close it ends
        fw->shown = false;
        fw->hidden_cb();
        run_ui(h, 20);
        CHECK(!h.isDown() && ha.ui_state("Test Gain") == 0);
        ha.toggle_ui("Test Gain");
        run_ui(h, 20);
        h.set_exit_on_close(true);
        fw->shown = false;
        fw->hidden_cb();
        run_ui(h, 60);
        CHECK(h.isDown());
        // the view was removed before the window was destroyed
        CHECK(window_destroyed && view_removed_when_window_died == removed0 + 1);
        CHECK(ivar("test_view_fd_write_end") == -1);          // the plugin cleaned up its fd and timer
    }

    // start hidden and the start geometry, and a host without a window factory
    {
        Loaded L;
        FakeWindow* fw = nullptr;
        L.host->set_window_factory([&]() { auto w = std::make_unique<FakeWindow>(); fw = w.get(); return w; });
        L.host->setStartHidden(true);
        L.host->setStartGeometry(40, 50, 600, 300);
        CHECK(L.load(SINGLE, bundle));
        CHECK(L.host->initUi());
        L.host->setRun();
        CHECK(fw && !fw->shown && fw->has_start && fw->start_geo.x == 40 && fw->start_geo.h == 300);
        CHECK(HostActions::global().ui_state("Test Gain") == 0);        // a GUI, hidden
        HostActions::global().toggle_ui("Test Gain");
        run_ui(*L.host, 20);
        CHECK(fw->shown);
        L.host->closeHost();
        Loaded N0;
        CHECK(N0.load(SINGLE, bundle));
        CHECK(N0.host->initUi());
        CHECK(N0.host->is_nogui() && HostActions::global().ui_state("Test Gain") == -1);
        N0.host->closeHost();
    }

    // ---- input and output in the same memory: the plugin still gets its input ----
    {
        Loaded L;
        CHECK(L.load(SINGLE, bundle, true));
        L.host->initUi();
        dvar("test_gain") = 0.5;
        L.host->setRun();
        HostActions::global().set_control("Test Gain", 100, 0.5f);
        for (uint32_t i = 0; i < N; ++i) L.e->audio_in["in_L"]->buf[i] = 1.0f;
        L.e->run(N);
        bool ok = true;
        for (uint32_t i = 0; i < N; ++i) ok = ok && std::fabs(L.e->audio_in["in_L"]->buf[i] - 0.5f) < 1e-6f;
        CHECK(ok);
        L.host->closeHost();
    }

    // ---- another thread (ParamSlots) sets and reads while the audio runs ----
    {
        Loaded L;
        CHECK(L.load(SINGLE, bundle));
        L.host->initUi();
        L.host->setRun();
        auto& ha = HostActions::global();
        std::atomic<bool> stop{false};
        std::thread t([&]() {
            float v = 0.0f;
            while (!stop.load()) {
                v = v >= 1.0f ? 0.0f : v + 0.01f;
                ha.set_control("Test Gain", 100, v);
                (void)ha.get_control("Test Gain", 100);
                (void)ha.controls();
            }
        });
        for (int i = 0; i < 3000; ++i) L.e->run(64);
        stop.store(true);
        t.join();
        const float v = ha.get_control("Test Gain", 100);
        CHECK(v >= 0.0f && v <= 1.0f);
        L.host->closeHost();
    }

    // ---- the saved path is stale: the id finds the bundle in the search path ----
    {
        const std::string dir = bundle.substr(0, bundle.rfind('/'));
        setenv("VST3_PATH", dir.c_str(), 1);
        Loaded L;
        CHECK(L.load(SINGLE, "/nonexistent/old.vst3"));
        L.host->closeHost();
        Loaded M;
        CHECK(M.load(SINGLE, "/etc/passwd"));
        M.host->closeHost();
        setenv("VST3_PATH", "/nonexistent", 1);                      // nothing to find from here on
    }

    // ---- what is not a plugin ----
    {
        Loaded L;
        CHECK(!L.load("00000000000000000000000000000000", bundle));  // no such class
        CHECK(L.host->isDown());
        Loaded M;
        CHECK(!M.load(SINGLE, "/etc/passwd"));
        Loaded N2;
        CHECK(!N2.load("nothex", bundle));
        Vst3Host h;
        PluginRef lv2;
        lv2.id = "http://example.org/lv2";
        CHECK(!h.load(lv2));                                         // not a VST3 reference
    }

    std::printf(failed ? "%d FAILED\n" : "all ok\n", failed);
    return failed ? 1 : 0;
}
