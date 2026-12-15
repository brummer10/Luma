/*
 * ClapHostProcessTest.cpp - ClapHost with the test plugin and an engine that
 * the test drives by hand: ports, audio, MIDI, latency, state, shutdown.
 *
 *   g++ -std=c++17 -O1 -g -Wall -Wextra -pthread -ITHAP/clap -ILumaHost -ILumaHost/ClapHost \
 *       -ILumaHost/InterFaces -ILumaHost/Engines LumaHost/tests/ClapTestPlugin.cpp -shared -fPIC \
 *       -o /tmp/clapt/test.clap
 *   g++ -std=c++17 -O1 -g -Wall -Wextra -pthread -ITHAP/clap -ILumaHost -ILumaHost/ClapHost \
 *       -ILumaHost/InterFaces -ILumaHost/Engines LumaHost/tests/ClapHostProcessTest.cpp \
 *       -o /tmp/clap_process_test -ldl && /tmp/clap_process_test /tmp/clapt/test.clap
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "ClapHost.hpp"
#include <cmath>
#include <map>
#include <atomic>
#include <thread>
#include <unistd.h>

static void* lib_sym(const std::string& path, const char* name) {
    void* l = dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD);
    return l ? dlsym(l, name) : nullptr;
}
static int failed = 0;
static int gui_destroyed_when_window_died = -1;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failed; } } while (0)

struct TestAudioPort : IAudioPort {
    std::vector<float> buf = std::vector<float>(16384, 0.0f);
    float* ext = nullptr;                       // set: the port uses the memory of another one
    float* audio_buffer(uint32_t) override { return ext ? ext : buf.data(); }
};

struct TestMidiBuffer : IMidiBuffer {
    struct Ev { uint32_t frame; std::vector<uint8_t> data; };
    std::vector<Ev> ev;
    DspMidiEvent last;
    void clear() override { ev.clear(); }
    uint32_t event_count() const override { return (uint32_t)ev.size(); }
    bool get_event(uint32_t i, DspMidiEvent& e) override {
        if (i >= ev.size()) return false;
        e.frame = ev[i].frame; e.data = ev[i].data.data(); e.size = (uint32_t)ev[i].data.size();
        return true;
    }
    bool write_event(uint32_t frame, const uint8_t* d, uint32_t n) override {
        ev.push_back({frame, std::vector<uint8_t>(d, d + n)});
        return true;
    }
};

struct TestMidiPort : IMidiPort {
    TestMidiBuffer mb;
    IMidiBuffer* midi_buffer(uint32_t) override { return &mb; }
};

struct TestEngine : IDspEngine {
    std::string name;
    ProcessCallback cb = nullptr;
    void* ud = nullptr;
    bool active = false, closed = false;
    bool alias = false;                         // the outputs share the memory of the inputs
    uint32_t latency = 0;
    std::map<std::string, TestAudioPort*> audio_in, audio_out;
    std::map<std::string, TestMidiPort*> midi_in, midi_out;

    bool open(const std::string& n) override { name = n; return true; }
    bool activate() override { active = true; return true; }
    void deactivate() override { active = false; }
    void close() override { closed = true; }
    std::string instance_name() const override { return name; }
    uint32_t sample_rate() const override { return 48000; }
    uint32_t buffer_size() const override { return 256; }
    void set_process_callback(ProcessCallback c, void* u) override { cb = c; ud = u; }
    void set_latency(uint32_t s) override { latency = s; }
    std::unique_ptr<IDspPort> create_audio_port(const std::string& n, bool in) override {
        auto p = std::make_unique<TestAudioPort>();
        if (alias && !in) p->ext = audio_in[n == "out_L" ? "in_L" : "in_R"]->buf.data();
        (in ? audio_in : audio_out)[n] = p.get();
        return p;
    }
    std::unique_ptr<IDspPort> create_midi_port(const std::string& n, bool in) override {
        auto p = std::make_unique<TestMidiPort>();
        (in ? midi_in : midi_out)[n] = p.get();
        return p;
    }
    void run(uint32_t n) { if (cb) cb(n, ud); }
};

// a window without a toolkit: records what the host does with it
struct FakeWindow : IHostWindow {
    bool resizable = false;                          // what the host told: the GUI can be resized
    bool created = false, shown = false, destroyed = false;
    int w = 0, h = 0;
    std::vector<std::pair<int, int>> resizes;
    unsigned long transient = ~0ul;
    UiGeometry start_geo;
    bool has_start = false;
    std::function<void(int, int)> resize_cb;
    std::function<void()> hidden_cb;
    int* gui_destroyed_counter = nullptr;
    bool* destroyed_out = nullptr;                 // the host frees the window: the test keeps the result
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
        destroyed = true;
        if (destroyed_out) *destroyed_out = true;
        if (gui_destroyed_counter) gui_destroyed_when_window_died = *gui_destroyed_counter;
    }
};

// call runUi() for a while: timers and requests are served there
static void run_ui(ClapHost& h, int ms) {
    for (int t = 0; t < ms; t += 5) { h.runUi(); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
}

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: %s test.clap\n", argv[0]); return 2; }
    const std::string path = argv[1];

    // counters of the plugin, read from the same library
    void* lib = dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD);
    auto var = [&](const char* n) { return lib ? (int*)dlsym(lib, n) : nullptr; };

    auto host = std::make_unique<ClapHost>();
    auto eng = std::make_unique<TestEngine>();
    TestEngine* e = eng.get();
    host->set_engine(std::move(eng));

    PluginRef ref;
    ref.format = PluginFormat::CLAP;
    ref.id = "test.gain";
    ref.path = path;
    CHECK(host->load(ref));
    lib = dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD);   // the host has it open now
    CHECK(lib != nullptr);
    CHECK(host->format() == PluginFormat::CLAP);
    CHECK(e->name == "Test Gain");

    // ports: main stereo in/out, a mono sidechain, a note in and out
    CHECK(e->audio_in.count("in_L") && e->audio_in.count("in_R"));
    CHECK(e->audio_in.count("in_Sidechain"));
    CHECK(e->audio_in.size() == 3);
    CHECK(e->audio_out.count("out_L") && e->audio_out.count("out_R"));
    CHECK(e->audio_out.size() == 2);
    CHECK(e->midi_in.count("midi_in") && e->midi_out.count("midi_out"));
    CHECK(e->latency == 64);                            // from the latency extension
    CHECK(*var("test_max_frames") == 8192);

    CHECK(host->initUi());
    CHECK(e->active);
    host->setRun();

    // audio: gain 0.5
    const uint32_t N = 256;
    for (uint32_t i = 0; i < N; ++i) {
        e->audio_in["in_L"]->buf[i] = 1.0f;
        e->audio_in["in_R"]->buf[i] = (i % 2) ? -0.5f : 0.5f;
    }
    e->run(N);
    CHECK(*var("test_process_calls") == 1);
    bool ok = true;
    for (uint32_t i = 0; i < N; ++i) {
        ok = ok && std::fabs(e->audio_out["out_L"]->buf[i] - 0.5f) < 1e-6f;
        ok = ok && std::fabs(e->audio_out["out_R"]->buf[i] - ((i % 2) ? -0.25f : 0.25f)) < 1e-6f;
    }
    CHECK(ok);

    // MIDI in -> the plugin -> MIDI out (note on, note off, a controller)
    auto& min = e->midi_in["midi_in"]->mb;
    min.ev.push_back({10, {0x90, 60, 100}});
    min.ev.push_back({20, {0x80, 60, 0}});
    min.ev.push_back({30, {0xB0, 7, 64}});
    e->run(N);
    CHECK(*var("test_note_ons") == 1);
    CHECK(*var("test_midi_events") == 3);
    auto& mout = e->midi_out["midi_out"]->mb;
    CHECK(mout.ev.size() == 3);
    if (mout.ev.size() == 3) {
        CHECK(mout.ev[0].frame == 10 && mout.ev[0].data == std::vector<uint8_t>({0x90, 60, 100}));
        CHECK(mout.ev[1].data[0] == 0x80);
        CHECK(mout.ev[2].data.size() == 3 && mout.ev[2].data[0] == 0xB0);
    }
    // the output is cleared in every cycle
    min.ev.clear();
    e->run(N);
    CHECK(mout.ev.empty());

    // parameters: the controls of HostActions
    {
        auto& ha = HostActions::global();
        auto all = ha.controls();
        const HostActions::PluginControls* pc = nullptr;
        for (auto& c : all) if (c.name == "Test Gain") pc = &c;
        CHECK(pc != nullptr);
        if (pc) {
            // hidden (102) and read only (103) are not offered
            CHECK(pc->controls.size() == 2);
            if (pc->controls.size() == 2) {
                const auto& g = pc->controls[0];
                CHECK(g.port == 100 && g.symbol == "100" && g.name == "Gain" && g.group == "Main");
                CHECK(g.min == 0.0f && g.max == 1.0f && g.def == 0.5f && !g.stepped);
                const auto& m = pc->controls[1];
                CHECK(m.port == 101 && m.name == "Mode" && m.stepped && m.max == 3.0f);
            }
        }
        // the value the plugin has now
        CHECK(ha.get_control("Test Gain", 100, -1.0f) == 0.5f);
        CHECK(ha.get_control("Test Gain", 4711, -1.0f) == 0.0f);     // no such parameter

        // the host sets the gain: with the next block it is an event, the output follows
        ha.set_control("Test Gain", 100, 0.8f);
        CHECK(ha.get_control("Test Gain", 100) == 0.8f);
        for (uint32_t i = 0; i < N; ++i) e->audio_in["in_L"]->buf[i] = 1.0f;
        e->run(N);
        CHECK(std::fabs(e->audio_out["out_L"]->buf[0] - 0.8f) < 1e-6f);
        CHECK(*(double*)lib_sym(path, "test_gain") == (double)0.8f);
        // once: with no new set the plugin keeps it
        e->run(N);
        CHECK(std::fabs(e->audio_out["out_L"]->buf[0] - 0.8f) < 1e-6f);

        // out of range and stepped
        ha.set_control("Test Gain", 100, 5.0f);
        CHECK(ha.get_control("Test Gain", 100) == 1.0f);
        ha.set_control("Test Gain", 101, 1.6f);
        CHECK(ha.get_control("Test Gain", 101) == 2.0f);
        e->run(N);
        CHECK(*(double*)lib_sym(path, "test_mode") == 2.0);
        CHECK(std::fabs(e->audio_out["out_L"]->buf[0] - 1.0f) < 1e-6f);

        // the plugin changes it (its GUI): it comes with the events of the block
        typedef void (*SetGain)(double);
        ((SetGain)lib_sym(path, "test_gui_set_gain"))(0.25);
        CHECK(ha.get_control("Test Gain", 100) == 1.0f);             // not yet seen
        e->run(N);
        CHECK(ha.get_control("Test Gain", 100) == 0.25f);

        // the plugin tells by a rescan that its values changed (after a state, for example)
        typedef void (*Rescan)(double);
        ((Rescan)lib_sym(path, "test_rescan_gain"))(0.9);
        CHECK(ha.get_control("Test Gain", 100) == 0.25f);            // runUi() reads it
        host->runUi();
        CHECK(std::fabs(ha.get_control("Test Gain", 100) - 0.9f) < 1e-6f);
        // back to the default for the rest of the test
        ha.set_control("Test Gain", 100, 0.5f);
        e->run(N);
    }

    // another thread (ParamSlots) sets and reads the parameters while the audio runs
    {
        auto& ha = HostActions::global();
        std::atomic<bool> stop{false};
        std::thread t([&]() {
            float v = 0.0f;
            while (!stop.load()) {
                v = v >= 1.0f ? 0.0f : v + 0.01f;
                ha.set_control("Test Gain", 100, v);
                (void)ha.get_control("Test Gain", 100);
                std::vector<HostActions::CtrlInfo> list;
                (void)ha.controls();
            }
        });
        for (int i = 0; i < 3000; ++i) e->run(64);
        stop.store(true);
        t.join();
        const float v = ha.get_control("Test Gain", 100);
        CHECK(v >= 0.0f && v <= 1.0f);
        ha.set_control("Test Gain", 100, 0.5f);
        e->run(N);
    }

    // a block larger than the plugin was told: silence, no call
    const int calls = *var("test_process_calls");
    e->run(10000);
    CHECK(*var("test_process_calls") == calls);

    // state
    const std::string dir = "/tmp/clapt/state";
    CHECK(host->save_state(dir));
    *var("test_state_value") = 1;
    CHECK(host->restore_state(dir));
    CHECK(*var("test_state_value") == 7);

    // on_main_thread: the plugin asked for it in activate(), runUi() delivers it
    host->runUi();                                       // (the parameter test above ran it already)
    CHECK(*var("test_main_thread_calls") == 1);
    host->runUi();
    CHECK(*var("test_main_thread_calls") == 1);          // once per request
    // process() ran on an "audio thread", on_main_thread() on the main thread
    CHECK(*var("test_thread_bad") == 0 && *var("test_thread_ok") >= 4);

    // shutdown: the instance closes itself from runUi()
    CHECK(!host->isDown());
    host->request_shutdown();
    host->runUi();
    CHECK(host->isDown());
    CHECK(e->closed);
    CHECK(!e->active);

    // a second close and the destructor do no harm
    host->closeHost();
    host.reset();

    // the GUI: embedded into a window, timers, fds, resizing, show/hide
    {
        const int created0 = *var("test_gui_created");
        ClapHost h;
        auto eng3 = std::make_unique<TestEngine>();
        h.set_engine(std::move(eng3));
        FakeWindow* fw = nullptr;
        bool window_destroyed = false;
        h.set_window_factory([&fw, &var, &window_destroyed]() {
            auto w = std::make_unique<FakeWindow>();
            fw = w.get();
            w->destroyed_out = &window_destroyed;
            w->gui_destroyed_counter = var("test_gui_destroyed");
            return w;
        });
        CHECK(h.load(ref));
        CHECK(h.is_nogui());                              // not before initUi()
        CHECK(h.initUi());
        h.setRun();
        CHECK(fw && fw->created && !h.is_nogui());
        CHECK(*var("test_gui_created") == created0 + 1);
        CHECK(fw->w == 320 && fw->h == 200);              // the size the plugin gave
        CHECK(fw->resizable);                              // the plugin can resize: the window may be resized
        CHECK((unsigned long)*(unsigned long*)lib_sym(path, "test_gui_parent") == 0xBEEF);
        CHECK(*var("test_gui_set_size_calls") == 1);      // the plugin can resize: told its size
        CHECK(fw->shown && fw->transient != ~0ul);        // shown, above the patchbay
        CHECK(HostActions::global().ui_state("Test Gain") == 1);
        int gx, gy, gw, gh;
        CHECK(HostActions::global().ui_geometry("Test Gain", gx, gy, gw, gh) && gx == 11 && gy == 22 && gw == 320);

        // timers: the plugin asked for 20 ms, on the third tick it asks for a bigger GUI
        const int ticks0 = *var("test_timer_ticks");
        run_ui(h, 400);
        CHECK(*var("test_timer_ticks") >= ticks0 + 3);
        CHECK(*var("test_resize_accepted") == 1);
        CHECK(!fw->resizes.empty() && fw->resizes.back() == std::make_pair(500, 400));

        // a file descriptor of the plugin
        const int fds0 = *var("test_fd_events");
        CHECK(*var("test_fd_write_end") >= 0 && write(*var("test_fd_write_end"), "x", 1) == 1);
        run_ui(h, 40);
        CHECK(*var("test_fd_events") == fds0 + 1);

        // the user resizes the window: the plugin rounds it, the window follows
        const int sets0 = *var("test_gui_set_size_calls");
        fw->resize_cb(453, 377);
        run_ui(h, 20);
        CHECK(*var("test_gui_set_size_calls") == sets0 + 1);
        CHECK(*var("test_gui_w") == 450 && *var("test_gui_h") == 370);
        CHECK(fw->resizes.back() == std::make_pair(450, 370));
        // the same size again: no echo
        const int sets1 = *var("test_gui_set_size_calls");
        fw->resize_cb(450, 370);
        run_ui(h, 20);
        CHECK(*var("test_gui_set_size_calls") == sets1);

        // hide and show through the host actions (patchbay)
        const int hid0 = *var("test_gui_hidden"), shown0 = *var("test_gui_shown");
        HostActions::global().toggle_ui("Test Gain");
        run_ui(h, 20);
        CHECK(!fw->shown && HostActions::global().ui_state("Test Gain") == 0);
        CHECK(*var("test_gui_hidden") == hid0 + 1);
        HostActions::global().toggle_ui("Test Gain");
        run_ui(h, 20);
        CHECK(fw->shown && HostActions::global().ui_state("Test Gain") == 1);
        CHECK(*var("test_gui_shown") == shown0 + 1);

        // the user closes the window: the plugin is told, the instance runs on
        fw->shown = false;
        fw->hidden_cb();
        run_ui(h, 20);
        CHECK(!h.isDown() && HostActions::global().ui_state("Test Gain") == 0);
        CHECK(*var("test_gui_hidden") == hid0 + 2);
        // with exit on close the instance ends
        HostActions::global().toggle_ui("Test Gain");
        run_ui(h, 20);
        h.set_exit_on_close(true);
        fw->shown = false;
        fw->hidden_cb();
        run_ui(h, 60);
        CHECK(h.isDown());
        // the GUI of the plugin was destroyed before the window
        CHECK(window_destroyed && gui_destroyed_when_window_died == created0 + 1);
        CHECK(*var("test_fd_write_end") == -1);            // the plugin cleaned up its fd and timer
    }

    // start hidden and the start geometry
    {
        ClapHost h;
        h.set_engine(std::make_unique<TestEngine>());
        FakeWindow* fw = nullptr;
        h.set_window_factory([&fw]() { auto w = std::make_unique<FakeWindow>(); fw = w.get(); return w; });
        h.setStartHidden(true);
        h.setStartGeometry(40, 50, 600, 300);
        CHECK(h.load(ref));
        CHECK(h.initUi());
        h.setRun();
        const int shown0 = *var("test_gui_shown");
        CHECK(fw && !fw->shown && fw->has_start && fw->start_geo.x == 40 && fw->start_geo.h == 300);
        CHECK(HostActions::global().ui_state("Test Gain") == 0);   // there is a GUI, hidden
        HostActions::global().toggle_ui("Test Gain");
        run_ui(h, 20);
        CHECK(fw->shown && *var("test_gui_shown") == shown0 + 1);
        h.closeHost();
    }

    // a host without a window factory runs the plugin without its GUI
    {
        const int created0 = *var("test_gui_created");
        ClapHost h;
        h.set_engine(std::make_unique<TestEngine>());
        CHECK(h.load(ref));
        CHECK(h.initUi());
        CHECK(h.is_nogui() && *var("test_gui_created") == created0);
        CHECK(HostActions::global().ui_state("Test Gain") == -1);
        h.closeHost();
    }

    // input and output in the same memory: the plugin still gets its input. The
    // outputs are cleared before process(), without a copy of the input it is gone.
    {
        ClapHost h;
        auto eng2 = std::make_unique<TestEngine>();
        TestEngine* e2 = eng2.get();
        e2->alias = true;
        h.set_engine(std::move(eng2));
        CHECK(h.load(ref));
        CHECK(h.initUi());
        for (uint32_t i = 0; i < N; ++i) e2->audio_in["in_L"]->buf[i] = 1.0f;
        e2->run(N);
        bool in_place = true;
        for (uint32_t i = 0; i < N; ++i)
            in_place = in_place && std::fabs(e2->audio_in["in_L"]->buf[i] - 0.5f) < 1e-6f;
        CHECK(in_place);
        h.closeHost();
    }

    // the saved path is stale: the id finds the file in the search path
    {
        const std::string dir = path.substr(0, path.rfind('/'));
        setenv("CLAP_PATH", dir.c_str(), 1);
        ClapHost h;
        h.set_engine(std::make_unique<TestEngine>());
        PluginRef r = ref;
        r.path = "/nonexistent/old.clap";
        CHECK(h.load(r));
        h.closeHost();
        // a file without that id is skipped the same way
        ClapHost h2;
        h2.set_engine(std::make_unique<TestEngine>());
        r.path = "/etc/passwd";
        CHECK(h2.load(r));
        h2.closeHost();
        setenv("CLAP_PATH", "/nonexistent", 1);          // nothing to find from here on
    }

    // a plugin that does not exist, a file that is no plugin
    {
        ClapHost h;
        h.set_engine(std::make_unique<TestEngine>());
        PluginRef r;
        r.format = PluginFormat::CLAP;
        r.id = "no.such.plugin";
        r.path = path;
        CHECK(!h.load(r));
        CHECK(h.isDown());
    }
    {
        ClapHost h;
        h.set_engine(std::make_unique<TestEngine>());
        PluginRef r;
        r.format = PluginFormat::CLAP;
        r.id = "test.gain";
        r.path = "/etc/passwd";
        CHECK(!h.load(r));
        PluginRef lv2;
        lv2.id = "http://example.org/lv2";
        ClapHost h2;
        CHECK(!h2.load(lv2));                            // not a CLAP reference
    }

    std::printf(failed ? "%d FAILED\n" : "all ok\n", failed);
    return failed ? 1 : 0;
}
