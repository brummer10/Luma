
/*
 * CmdParser.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */


/****************************************************************
        CmdParser.h  parse command-line args
                        
****************************************************************/

#pragma once

#include <optional>
#include <string>
#include <iostream>
#include <cstring>
#include <cstdlib>
#include <vector>

struct CmdParser {

    struct CmdOptions {
        std::optional<std::string> uri;
        std::optional<std::string> preset;
    };

    std::vector<CmdOptions> opt;
    bool patchbay = true;
    bool internal = false;
    bool uri = false;
    std::string session;                    // session directory to load at start

    void printUsage(const char* progName) {
        std::cout
            << "\nUsage: " << progName << " [options]\n"
            << "    Options:\n"
            << "      -u, --uri <name>       plugin uri or name to load\n"
            << "      -p, --preset <name>    preset uri or Label to load\n\n"
#ifndef NOGUI
            << "      -b, --patchbay         open the patchbay window at start (default)\n"
            << "      -l, --loader           open the Plugin browser window at start\n"
            << "      -s, --session <dir>    load the session in <dir> at start\n"
            << "      -i, --internal         use the internal engine: one JACK client\n"
            << "                             with an internal graph, plugins are\n"
            << "                             connected in the patchbay\n"
            << "      --no-pw-jack           don't start with pw-jack when no JACK server\n"
            << "                             runs but PipeWire (or set LUMA_NO_PWJACK)\n\n"
#endif
            << "      -h, --help             print this help and exit\n"
            << "      default: (no option)   show plugin list\n\n";
    }

    static bool parseFloat(const char* str, float& out) {
        char* end = nullptr;
        out = std::strtof(str, &end);
        return end != str && *end == '\0';
    }

    static bool parseInt(const char* str, int& out) {
        char* end = nullptr;
        out = (int)std::strtod(str, &end);
        return end != str && *end == '\0';
    }

    bool parseCmdLine(int argc, char** argv) {
        int countPlugins = 0;
        int count = 0;
        opt.reserve(4);
        for (int i = 1; i < argc; ++i) {
            const char* arg = argv[i];

            if (std::strcmp(arg, "-u") == 0 || std::strcmp(arg, "--uri") == 0) {
                if (i + 1 >= argc) {
                    std::cerr << "Error: --uri requires a string\n";
                    return false;
                }
                uri = true;
                opt.push_back({argv[++i], ""});
                ++countPlugins;
            } else if (std::strcmp(arg, "-p") == 0 || std::strcmp(arg, "--preset") == 0) {
                if (i + 1 >= argc) {
                    std::cerr << "Error: --preset requires a string\n";
                    return false;
                }
                if (countPlugins < count) {
                    std::cerr << "Error: --preset requires a --uri before\n";
                    return false;
                }
                opt[countPlugins-1].preset = argv[++i];
            } else if (std::strcmp(arg, "-b") == 0 || std::strcmp(arg, "--patchbay") == 0) {
                patchbay = true;
            } else if (std::strcmp(arg, "-l") == 0 || std::strcmp(arg, "--loader") == 0) {
                patchbay = false;
            } else if (std::strcmp(arg, "-s") == 0 || std::strcmp(arg, "--session") == 0) {
                if (i + 1 >= argc) {
                    std::cerr << "Error: --session requires a directory\n";
                    return false;
                }
                session = argv[++i];
            } else if (std::strcmp(arg, "-i") == 0 || std::strcmp(arg, "--internal") == 0) {
                internal = true;
            } else if (std::strcmp(arg, "--no-pw-jack") == 0) {
                // handled at the start of main(), see PwJack.h
            } else if (std::strcmp(arg, "-h") == 0 || std::strcmp(arg, "--help") == 0) {
                return false;
            }
            ++count;
        }
        return true;
    }

};
