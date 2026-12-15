/*
 * ClapScanTest.cpp
 *
 * Lists the CLAP plugins of the search path (or of the directories given as
 * arguments) and checks the scanner on the way.
 *
 *   g++ -std=c++17 -ITHAP/clap -ILumaHost/ClapHost LumaHost/tests/ClapScanTest.cpp -o ClapScanTest -ldl
 *   ./ClapScanTest                        # $CLAP_PATH or the default directories
 *   ./ClapScanTest LumaPlugin/build       # these directories
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "ClapScanner.hpp"
#include <cstdio>

int main(int argc, char** argv) {
    ClapScanner scanner;
    std::vector<std::string> dirs;
    for (int i = 1; i < argc; ++i) dirs.push_back(argv[i]);
    if (dirs.empty()) dirs = ClapScanner::search_paths();

    std::printf("search path:\n");
    for (const auto& d : dirs) std::printf("  %s\n", d.c_str());

    const auto plugins = scanner.scan(dirs);
    std::printf("%zu plugins\n", plugins.size());
    for (const auto& p : plugins) {
        std::printf("\n%s\n  id:       %s\n  vendor:   %s\n  version:  %s\n  file:     %s [%u]\n  features:",
                    p.name.c_str(), p.id.c_str(), p.vendor.c_str(), p.version.c_str(),
                    p.path.c_str(), p.index);
        for (const auto& f : p.features) std::printf(" %s", f.c_str());
        std::printf("\n");
    }
    return 0;
}
