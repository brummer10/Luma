/*
 * ParamSlotsTest.cpp
 *
 * ParamSlots with fake plugins: the slots, the names, what the host sets, and
 * that a slot stays a knob when the state is loaded again.
 *
 * Build:  g++ -std=c++17 -O1 -g -pthread -ILuma -ILumaHost/InterFaces -ITHAP \
 *             LumaHost/tests/ParamSlotsTest.cpp -o /tmp/param_slots_test && /tmp/param_slots_test
 * Add -fsanitize=address,undefined or -fsanitize=thread to look for more.
 */

#include "ParamSlots.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

// A plugin in the registry with a few knobs
struct FakePlugin {
    std::array<std::atomic<float>, 128> value;      // set by our thread, read by the test
    std::vector<HostActions::CtrlInfo> knobs;
    FakePlugin() { for (auto& v : value) v.store(0.0f); }
};

static std::map<std::string, std::shared_ptr<FakePlugin>> g_plugins;

static HostActions::CtrlInfo knob(uint32_t port, const char* sym, const char* name,
                                  float mn, float mx, float def, bool stepped = false) {
    HostActions::CtrlInfo c;
    c.port = port; c.symbol = sym; c.name = name; c.min = mn; c.max = mx; c.def = def; c.stepped = stepped;
    return c;
}

static void add(HostActions& a, const std::string& name, const std::string& uri,
                std::vector<HostActions::CtrlInfo> knobs) {
    auto p = std::make_shared<FakePlugin>();
    p->knobs = knobs;
    for (auto& k : knobs) p->value[k.port].store(k.def);
    g_plugins[name] = p;
    HostActions::Entry e;
    e.uri = uri;
    e.list_controls = [p](std::vector<HostActions::CtrlInfo>& out) { out = p->knobs; };
    e.set_control = [p](uint32_t port, float v) { p->value[port].store(v); };
    e.get_control = [p](uint32_t port) { return p->value[port].load(); };
    a.add(name, std::move(e));
}

static void rm(HostActions& a, const std::string& name) {
    a.remove(name);
    g_plugins.erase(name);
}

int main() {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / "param-slots-test";
    fs::remove_all(tmp);
    fs::create_directories(tmp);

    int notified = 0;
    // 1) nothing loaded: all hidden, called "-"
    {
        HostActions a;
        Params p;
        ParamSlots s(p, a, [&] { ++notified; }, false);
        CHECK(p.getParamCount() == ParamSlots::POOL);
        for (int i = 0; i < ParamSlots::POOL; ++i) {
            CHECK(p.isParamHidden(i));
            CHECK(p.getParameterInfo(i).name == "-");
        }

        // 2) a plugin: its knobs take the first slots
        add(a, "Amp", "urn:amp", { knob(3, "gain", "Gain", 0, 10, 5),
                                   knob(4, "mode", "Mode", 0, 2, 1, true) });
        s.rebuild();
        CHECK(notified == 1);
        CHECK(!p.isParamHidden(0) && !p.isParamHidden(1) && p.isParamHidden(2));
        CHECK(p.getParameterInfo(0).name == "Amp: Gain");
        CHECK(p.getParameterInfo(0).group == "Amp");
        CHECK(p.getParameterInfo(0).max == 10 && p.getParameterInfo(0).def == 5);
        CHECK(p.getParameterInfo(1).isStepped);
        CHECK(s.value(0) == 5.0f && s.value(1) == 1.0f);   // what the plugin has now
        s.rebuild();                                      // nothing new: no notification
        CHECK(notified == 1);

        // 3) what the host sets reaches the plugin, stepped and clamped
        s.parameter_changed(0, 7.5);
        s.parameter_changed(1, 1.6);
        s.apply_dirty();
        CHECK(g_plugins["Amp"]->value[3].load() == 7.5f);
        CHECK(g_plugins["Amp"]->value[4].load() == 2.0f);
        s.parameter_changed(0, 99.0);
        s.apply_dirty();
        CHECK(g_plugins["Amp"]->value[3].load() == 10.0f);
        s.parameter_changed(5, 1.0);                       // a free slot: nothing happens
        s.apply_dirty();

        // 4) a second plugin gets the next slots, the first keeps its own
        add(a, "Verb", "urn:verb", { knob(1, "mix", "Mix", 0, 1, 0.3f) });
        s.rebuild();
        CHECK(s.slot(0).inst == "Amp" && s.slot(2).inst == "Verb" && s.slot(2).symbol == "mix");
        CHECK(p.getParameterInfo(2).name == "Verb: Mix");

        // 5) the first goes: its slots are free, the second doesn't move
        rm(a, "Amp");
        s.rebuild();
        CHECK(p.isParamHidden(0) && p.isParamHidden(1) && !p.isParamHidden(2));
        CHECK(p.getParameterInfo(0).name == "-");
        CHECK(s.slot(2).inst == "Verb");
        // a new plugin takes the first free slots
        add(a, "Amp2", "urn:amp", { knob(3, "gain", "Gain", 0, 10, 2) });
        s.rebuild();
        CHECK(s.slot(0).inst == "Amp2");

        // 6) the table goes with the state
        CHECK(s.save(tmp));
    }

    // 7) the state is loaded again: the plugins come in the order they were saved,
    // under other names, and each knob gets its slot back
    {
        g_plugins.clear();
        HostActions a;
        Params p;
        ParamSlots s(p, a, nullptr, false);
        s.load(tmp);
        // the other way round than they were saved: the first plugin of the session
        // comes first, as the session loads it. Verb was saved in slot 2, Amp2 in 0
        add(a, "Amp-x", "urn:amp", { knob(3, "gain", "Gain", 0, 10, 2) });
        s.rebuild();
        CHECK(s.slot(0).inst == "Amp-x" && s.slot(0).symbol == "gain");
        add(a, "Verb-x", "urn:verb", { knob(1, "mix", "Mix", 0, 1, 0.3f) });
        s.rebuild();
        CHECK(s.slot(2).inst == "Verb-x");         // not slot 1: it was slot 2 before
        CHECK(p.getParameterInfo(2).name == "Verb-x: Mix");
        CHECK(p.isParamHidden(1));
    }

    // 8) two plugins of the same kind are told apart by their number
    {
        g_plugins.clear();
        HostActions a;
        Params p;
        ParamSlots s(p, a, nullptr, false);
        add(a, "Amp", "urn:amp", { knob(3, "gain", "Gain", 0, 10, 1) });
        add(a, "Amp-2", "urn:amp", { knob(3, "gain", "Gain", 0, 10, 2) });
        s.rebuild();
        CHECK(s.slot(0).inst == "Amp" && s.slot(1).inst == "Amp-2");
        CHECK(s.save(tmp));
        HostActions a2;
        Params p2;
        ParamSlots s2(p2, a2, nullptr, false);
        s2.load(tmp);
        add(a2, "A", "urn:amp", { knob(3, "gain", "Gain", 0, 10, 1) });
        add(a2, "B", "urn:amp", { knob(3, "gain", "Gain", 0, 10, 2) });
        s2.rebuild();
        CHECK(s2.slot(0).inst == "A" && s2.slot(1).inst == "B");
    }

    // 9) the pool is full: the rest has no slot, nothing breaks
    {
        g_plugins.clear();
        HostActions a;
        Params p;
        int n = 0;
        ParamSlots s(p, a, [&] { ++n; }, false);
        std::vector<HostActions::CtrlInfo> many;
        for (uint32_t i = 0; i < 100; ++i)
            many.push_back(knob(i, ("k" + std::to_string(i)).c_str(), "K", 0, 1, 0));
        add(a, "Big", "urn:big", many);
        s.rebuild();
        for (int i = 0; i < ParamSlots::POOL; ++i) CHECK(s.slot(i).used);
        CHECK(s.slot(ParamSlots::POOL - 1).symbol == "k63");
    }

    // 9b) a knob turned in the GUI of a plugin goes to the host, what the host sets doesn't
    {
        g_plugins.clear();
        HostActions a;
        Params p;
        ParamSlots s(p, a, nullptr, false);
        add(a, "Amp", "urn:amp", { knob(3, "gain", "Gain", 0, 10, 5),
                                   knob(4, "mode", "Mode", 0, 2, 1, true) });
        s.rebuild();
        s.poll_controls();                                  // nothing changed
        CHECK(!p.isParamDirty(0) && !p.isParamDirty(1) && !p.controllerChanged.load());
        g_plugins["Amp"]->value[3].store(8.0f);             // the GUI
        s.poll_controls();
        CHECK(p.isParamDirty(0) && p.controllerChanged.load());
        CHECK(s.value(0) == 8.0f && !p.isParamDirty(1));
        p.setParamDirty(0, false);                          // the wrapper has sent it
        p.controllerChanged.store(false);
        s.poll_controls();                                  // the same value: nothing
        CHECK(!p.isParamDirty(0) && !p.controllerChanged.load());
        // the host sets a value, it is in the plugin, it doesn't come back
        s.parameter_changed(0, 3.0);
        s.apply_dirty();
        CHECK(g_plugins["Amp"]->value[3].load() == 3.0f);
        s.poll_controls();
        CHECK(!p.isParamDirty(0) && !p.controllerChanged.load());
        // a list: stepped, and clamped
        g_plugins["Amp"]->value[4].store(1.4f);             // rounds to 1, what the host has: nothing
        g_plugins["Amp"]->value[3].store(50.0f);
        s.poll_controls();
        CHECK(!p.isParamDirty(1));
        g_plugins["Amp"]->value[4].store(1.6f);             // rounds to 2
        s.poll_controls();
        CHECK(p.isParamDirty(1) && s.value(1) == 2.0f);
        CHECK(p.isParamDirty(0) && s.value(0) == 10.0f);
        // the plugin goes: nothing to look at
        p.setParamDirty(0, false); p.setParamDirty(1, false); p.controllerChanged.store(false);
        rm(a, "Amp");
        s.poll_controls();
        CHECK(!p.controllerChanged.load());
    }

    // 10) with the thread: the registry tells it, it follows; and a parameter
    // set from another thread arrives
    {
        g_plugins.clear();
        HostActions a;
        Params p;
        std::atomic<int> n{0};
        ParamSlots s(p, a, [&] { ++n; });
        add(a, "Amp", "urn:amp", { knob(3, "gain", "Gain", 0, 10, 5) });
        for (int i = 0; i < 100 && n.load() == 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(n.load() > 0);
        CHECK(s.slot(0).used);
        std::thread audio([&] { for (int i = 0; i < 1000; ++i) s.parameter_changed(0, 1.0 + (i % 5)); });
        audio.join();
        s.parameter_changed(0, 4.0);
        for (int i = 0; i < 100 && g_plugins["Amp"]->value[3].load() != 4.0f; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(g_plugins["Amp"]->value[3].load() == 4.0f);
        // a knob turned in the GUI arrives at the host without a call from us
        g_plugins["Amp"]->value[3].store(9.0f);
        for (int i = 0; i < 100 && !p.controllerChanged.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(p.controllerChanged.load() && p.isParamDirty(0));
        rm(a, "Amp");
        for (int i = 0; i < 100 && s.slot(0).used; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(!s.slot(0).used);
    }

    fs::remove_all(tmp);
    std::puts("all param slot tests passed");
    return 0;
}
