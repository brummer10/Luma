#include "PluginState.h"
#include <cstdio>
#include <fstream>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static std::string slurp(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
static void put(const std::filesystem::path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(s.data(), (std::streamsize)s.size());
}

int main() {
    namespace fs = std::filesystem;
    fs::path base = fs::temp_directory_path() / "luma_pluginstate_test";
    fs::remove_all(base);

    // binary content, nested paths, an empty file, a big file
    std::string bin;
    for (int i = 0; i < 100000; ++i) bin.push_back((char)(i * 31 + (i >> 7)));
    put(base / "a" / "session.json", "{\"x\":1}");
    put(base / "a" / "plugins" / "P" / "state.ttl", std::string("with\0nul", 8));
    put(base / "a" / "big.bin", bin);
    put(base / "a" / "empty", "");

    std::string blob, err;
    CHECK(pluginstate::pack(base / "a", blob, err));
    CHECK(pluginstate::unpack(blob, base / "b", err));
    CHECK(slurp(base / "b" / "session.json") == "{\"x\":1}");
    CHECK(slurp(base / "b" / "plugins" / "P" / "state.ttl") == std::string("with\0nul", 8));
    CHECK(slurp(base / "b" / "big.bin") == bin);
    CHECK(fs::exists(base / "b" / "empty") && fs::file_size(base / "b" / "empty") == 0);

    // not ours, cut off at every length: never accepted, never crashes
    CHECK(!pluginstate::unpack("", base / "c", err));
    CHECK(!pluginstate::unpack("something else", base / "c", err));
    for (size_t n = 10; n < blob.size() && n < 400; ++n)
        pluginstate::unpack(blob.substr(0, n), base / "d", err);
    CHECK(!pluginstate::unpack(blob.substr(0, blob.size() - 1), base / "e", err));

    // a path that leaves the directory
    for (const char* evil : {"../evil", "/tmp/evil", "a/../../evil", ""}) {
        std::string b = pluginstate::MAGIC;
        pluginstate::put32(b, (uint32_t)std::string(evil).size());
        b += evil;
        pluginstate::put64(b, 3);
        b += "xyz";
        CHECK(!pluginstate::unpack(b, base / "f", err));
    }
    CHECK(!fs::exists(base / "evil") && !fs::exists("/tmp/evil"));

    // sizes that don't fit
    {
        std::string b = pluginstate::MAGIC;
        pluginstate::put32(b, 0xffffffffu);
        CHECK(!pluginstate::unpack(b, base / "g", err));
        b = pluginstate::MAGIC;
        pluginstate::put32(b, 1); b += "x";
        pluginstate::put64(b, ~0ull);
        CHECK(!pluginstate::unpack(b, base / "g", err));
    }

    fs::remove_all(base);
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("all plugin state tests passed\n");
    return 0;
}
