/*
 * JsfxHostTest.cpp - scan and run a JSFX effect without JACK: ports, audio,
 * sliders, MIDI, latency and state.
 *
 * Argument: a directory to write the test effect into.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <cstdio>
#include <cstdlib>

#include "JsfxHost.hpp"
#include "TestEngine.hpp"

static int failed = 0;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++failed; } } while (0)

static const char* EFFECT = R"(desc:Luma Test: Gain
slider1:0.5<0,1,0.01>Gain
slider2:1<0,2,1{Off,Normal,Invert}>Mode
slider3:0<0,100,1>-Hidden
in_pin:left
in_pin:right
out_pin:left
out_pin:right
@init
count = 0;
pdc_delay = 32;
// binary literals which differ only behind a NUL must stay different
a = "x\0" "1"; b = "x\0" "2";
slider3 = str_getchar(b, 2);
@block
while (midirecv(ofs, m1, m2, m3)) ( midisend(ofs, m1, m2 + 1, m3); );
@sample
g = slider2 == 0 ? 0 : slider2 == 2 ? -slider1 : slider1;
spl0 *= g;
spl1 *= g;
@serialize
file_var(0, count);
)";

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    namespace fs = std::filesystem;
    const fs::path root = fs::path(argv[1]) / "Effects";
    fs::create_directories(root / "test");
    std::ofstream(root / "test" / "gain") << EFFECT;
    std::ofstream(root / "test" / "readme.md") << "desc:not an effect\n";
    setenv("LUMA_JSFX_PATH", root.c_str(), 1);

    const auto list = JsfxScanner().scan();
    CHECK(list.size() == 1);
    if (list.empty()) return 1;
    CHECK(list[0].id == "test/gain");

    HostActions actions;
    JsfxHost host;
    auto e = std::make_unique<TestEngine>();
    TestEngine* t = e.get();
    host.set_engine(std::move(e));
    host.setHostActions(&actions);
    CHECK(host.load({PluginFormat::JSFX, list[0].id, list[0].path}));
    if (failed) return 1;
    CHECK(host.initUi());
    host.setRun();
    const std::string name = host.getInstanceName();
    CHECK(name == "Luma Test- Gain");
    CHECK(t->audio_in.size() == 2 && t->audio_out.size() == 2);
    CHECK(t->midi_in.size() == 1 && t->midi_out.size() == 1);
    CHECK(t->latency == 32);
    CHECK(actions.get_control(name, 2) == '2');

    const auto controls = actions.controls();
    CHECK(controls.size() == 1 && controls[0].controls.size() == 2);   // the hidden one is not listed

    auto run = [&]() {
        for (auto& p : t->audio_in) std::fill(p.second->buf.begin(), p.second->buf.end(), 1.0f);
        t->run(256);
        return t->audio_out["out_L"]->buf[100];
    };
    CHECK(std::fabs(run() - 0.5f) < 1e-6f);
    actions.set_control(name, 0, 0.25f);
    CHECK(std::fabs(run() - 0.25f) < 1e-6f);
    actions.set_control(name, 1, 2.0f);
    CHECK(std::fabs(run() + 0.25f) < 1e-6f);

    const uint8_t note[3] = {0x90, 60, 100};
    t->midi_in["midi_in"]->mb.write_event(7, note, 3);
    run();
    const auto& out = t->midi_out["midi_out"]->mb.ev;
    CHECK(out.size() == 1 && out[0].frame == 7 && out[0].data[1] == 61);
    t->midi_in["midi_in"]->mb.clear();

    const std::string dir = (fs::path(argv[1]) / "state").string();
    CHECK(actions.save_state(name, dir));
    actions.set_control(name, 0, 1.0f);
    actions.set_control(name, 1, 1.0f);
    CHECK(std::fabs(run() - 1.0f) < 1e-6f);
    CHECK(actions.restore_state(name, dir));
    CHECK(std::fabs(actions.get_control(name, 0) - 0.25f) < 1e-6f);
    CHECK(std::fabs(run() + 0.25f) < 1e-6f);

    host.closeHost();
    CHECK(actions.names().empty());
    printf("%s\n", failed ? "failed" : "all tests passed");
    return failed ? 1 : 0;
}
