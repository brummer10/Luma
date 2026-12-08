/*
 * PwJack.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <jack/jack.h>

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

/****************************************************************
    PwJack.h - start Luma with pw-jack when there is no JACK server

    On a system with PipeWire the libjack of the system may be the one of
    jackd. When no jackd runs but PipeWire does, Luma starts itself again
    with pw-jack, which puts the libjack of PipeWire in front.

    Call it first thing in main(), before any thread exists.
    Not done when:
      - a JACK server answers (jackd, or PipeWire when its libjack is in use)
      - PipeWire doesn't run, or pw-jack isn't installed
      - LUMA_NO_PWJACK is set, or --no-pw-jack is on the command line
****************************************************************/

namespace pwjack {

inline void silent(const char*) {}
inline void to_stderr(const char* m) { std::fprintf(stderr, "%s\n", m); }

// Does a JACK server answer? Never starts one.
inline bool server_running() {
    jack_set_error_function(silent);
    jack_set_info_function(silent);
    jack_status_t st;
    jack_client_t* c = jack_client_open("luma-probe", JackNoStartServer, &st);
    jack_set_error_function(to_stderr);
    jack_set_info_function(to_stderr);
    if (!c) return false;
    jack_client_close(c);
    return true;
}

// Is there a PipeWire socket? The same place the PipeWire clients look.
inline bool pipewire_running() {
    const char* remote = std::getenv("PIPEWIRE_REMOTE");
    if (!remote || !*remote) remote = std::getenv("PIPEWIRE_CORE");
    if (!remote || !*remote) remote = "pipewire-0";
    std::string path = remote;
    if (path[0] != '/') {
        const char* dir = std::getenv("PIPEWIRE_RUNTIME_DIR");
        if (!dir || !*dir) dir = std::getenv("XDG_RUNTIME_DIR");
        if (!dir || !*dir) return false;
        path = std::string(dir) + "/" + remote;
    }
    struct stat s;
    return stat(path.c_str(), &s) == 0 && S_ISSOCK(s.st_mode);
}

inline std::string find_in_path(const char* name) {
    const char* p = std::getenv("PATH");
    if (!p) return {};
    std::string path = p;
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find(':', start);
        if (end == std::string::npos) end = path.size();
        std::string dir = path.substr(start, end - start);
        if (dir.empty()) dir = ".";
        std::string f = dir + "/" + name;
        if (access(f.c_str(), X_OK) == 0) return f;
        start = end + 1;
    }
    return {};
}

// allow_flag: --no-pw-jack is an option of this program (the NoGui build
// takes the plugin from the first argument and doesn't know it)
inline void maybe_restart(int argc, char** argv, bool allow_flag = true) {
    if (std::getenv("LUMA_PWJACK") || std::getenv("LUMA_NO_PWJACK")) return;
    if (allow_flag)
        for (int i = 1; i < argc; ++i)
            if (std::strcmp(argv[i], "--no-pw-jack") == 0) return;

    if (server_running()) return;
    if (!pipewire_running()) return;
    const std::string pwjack = find_in_path("pw-jack");
    if (pwjack.empty()) return;

    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    std::string self = argv[0];
    if (n > 0) { exe[n] = '\0'; self = exe; }

    setenv("LUMA_PWJACK", "1", 1);      // once is enough
    std::vector<char*> args;
    args.push_back(const_cast<char*>(pwjack.c_str()));
    args.push_back(const_cast<char*>(self.c_str()));
    for (int i = 1; i < argc; ++i) args.push_back(argv[i]);
    args.push_back(nullptr);

    std::fprintf(stderr, "Luma: no JACK server found, PipeWire is running: starting with pw-jack\n");
    execv(pwjack.c_str(), args.data());
    // exec failed: go on without
    std::fprintf(stderr, "Luma: could not start pw-jack\n");
}

} // namespace pwjack
