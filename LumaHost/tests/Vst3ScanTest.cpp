/*
 * Vst3ScanTest.cpp
 *
 * Lists the VST3 plugins of the search path (or of the directories given as
 * arguments) and checks the scanner on the way.
 *
 *   g++ -std=c++17 -ITHAP/vst3 -ILumaHost/Vst3Host LumaHost/tests/Vst3ScanTest.cpp -o Vst3ScanTest -ldl
 *   ./Vst3ScanTest                 # $VST3_PATH or the default directories
 *   ./Vst3ScanTest bin             # these directories
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "Vst3Scanner.hpp"
#include <cstdio>

int main(int argc, char** argv) {
    std::vector<std::string> dirs;
    for (int i = 1; i < argc; ++i) dirs.push_back(argv[i]);
    if (dirs.empty()) dirs = Vst3Scanner::search_paths();
    std::printf("search path:\n");
    for (const auto& d : dirs) std::printf("  %s\n", d.c_str());

    const auto plugins = Vst3Scanner().scan(dirs);
    std::printf("%zu plugins\n", plugins.size());
    int failed = 0;
    for (const auto& p : plugins) {
        std::printf("\n%s\n  id:        %s\n  vendor:    %s\n  version:   %s\n  category:  %s\n  file:      %s [%u]\n",
                    p.name.c_str(), p.id.c_str(), p.vendor.c_str(), p.version.c_str(),
                    p.categories.c_str(), p.path.c_str(), p.index);
        // the id goes to a TUID and back
        v3_tuid t;
        if (!Vst3Scanner::from_hex(p.id, t) || Vst3Scanner::hex(t) != p.id) {
            std::printf("  FAIL: the id does not survive from_hex\n");
            ++failed;
        }
    }
    return failed ? 1 : 0;
}
