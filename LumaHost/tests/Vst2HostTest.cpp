// Vst2Scanner and Vst2Host with the VST2 test plugin, no audio server.
// argv[1]: the directory of the test plugin

#include <cstdio>
#include <cstdlib>
#include <filesystem>

#include "Vst2Host.hpp"

// HostActions lists an instance by the name of its engine, DummyEngine has none
struct NamedEngine : DummyEngine {
    std::string instance_name() const override { return "test"; }
};

static int failed = 0;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++failed; } } while (0)

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const auto found = Vst2Scanner().scan({argv[1]});     // with a crashing and a hanging file
    CHECK(found.size() == 1);
    if (found.empty()) return 1;
    CHECK(found[0].name == "VST2 Test Gain");

    HostActions actions;
    Vst2Host host;
    host.setHostActions(&actions);
    host.set_engine(std::make_unique<NamedEngine>());
    CHECK(host.load({PluginFormat::VST2, found[0].id, found[0].path}));
    CHECK(host.initUi());
    const std::string name = host.getInstanceName();
    CHECK(name == "test");
    const auto all = actions.controls();
    CHECK(all.size() == 1 && all[0].controls.size() == 1);
    actions.set_control(name, 0, 0.25f);
    CHECK(actions.get_control(name, 0) == 0.25f);
    const std::string dir = std::string(argv[1]) + "/state";
    std::this_thread::sleep_for(std::chrono::milliseconds(200));   // a block applies it
    CHECK(actions.save_state(name, dir));
    CHECK(std::filesystem::file_size(dir + "/state.vst2") == 1 + sizeof(float));
    actions.set_control(name, 0, 0.75f);
    CHECK(actions.restore_state(name, dir));
    CHECK(actions.get_control(name, 0) == 0.25f);
    host.closeHost();

    Vst2Host bad;
    CHECK(!bad.load({PluginFormat::VST2, "00000000:none", "/nowhere/none.so"}));

    printf("%s\n", failed ? "vst2 host: FAILED" : "vst2 host: ok");
    return failed ? 1 : 0;
}
