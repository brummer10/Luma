/*
 * LadspaHostTest.cpp - scan and run a LADSPA plugin without JACK: ports, audio,
 * range hints, latency and state.
 *
 * Argument: the directory with ladspa_test.so (LadspaTestPlugin.c).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <cstdio>
#include <cstdlib>

#include "LadspaHost.hpp"
#include "TestEngine.hpp"

static int failed = 0;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++failed; } } while (0)

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    setenv("LADSPA_PATH", argv[1], 1);
    // a file which is no library must not stop the scan
    std::ofstream(std::string(argv[1]) + "/broken.so") << "no library";

    const auto list = LadspaScanner().scan();
    CHECK(list.size() == 2);
    if (list.size() != 2) return 1;
    CHECK(list[0].id == "ladspa_test.so:gain" && list[0].unique_id == 4711);

    HostActions actions;
    LadspaHost host;
    auto e = std::make_unique<TestEngine>();
    TestEngine* t = e.get();
    host.set_engine(std::move(e));
    host.setHostActions(&actions);
    CHECK(host.load({PluginFormat::LADSPA, list[0].id, list[0].path}));
    if (failed) return 1;
    CHECK(host.initUi());
    host.setRun();
    const std::string name = host.getInstanceName();
    CHECK(name == "Luma Test- Gain");
    CHECK(t->audio_in.size() == 1 && t->audio_out.size() == 1);

    const auto controls = actions.controls();
    CHECK(controls.size() == 1 && controls[0].controls.size() == 5);
    if (failed) return 1;
    const auto& c = controls[0].controls;
    CHECK(c[0].def == 0.5f);                                   // middle
    CHECK(c[1].stepped && c[1].steps == 1 && c[1].def == 0);   // toggled
    CHECK(c[2].stepped && c[2].steps == 7 && c[2].def == 8);   // integer
    CHECK(c[3].log && std::fabs(c[3].def - 200.0f) < 0.01f);   // logarithmic middle
    CHECK(c[4].max == t->sample_rate() * 0.5f && c[4].def == c[4].max);

    auto run = [&]() {
        for (auto& p : t->audio_in) std::fill(p.second->buf.begin(), p.second->buf.end(), 1.0f);
        t->run(256);
        return t->audio_out["out"]->buf[100];
    };
    CHECK(run() == 0.5f);
    CHECK(t->latency == 16);
    actions.set_control(name, 2, 0.25f);
    actions.set_control(name, 3, 1.0f);
    CHECK(run() == -0.25f);
    actions.set_control(name, 4, 3.4f);
    CHECK(actions.get_control(name, 4) == 3.0f);

    const std::string dir = std::string(argv[1]) + "/state";
    CHECK(actions.save_state(name, dir));
    actions.set_control(name, 2, 1.0f);
    actions.set_control(name, 3, 0.0f);
    CHECK(run() == 1.0f);
    CHECK(actions.restore_state(name, dir));
    CHECK(run() == -0.25f);

    host.closeHost();
    CHECK(actions.names().empty());
    printf("%s\n", failed ? "failed" : "all tests passed");
    return failed ? 1 : 0;
}
