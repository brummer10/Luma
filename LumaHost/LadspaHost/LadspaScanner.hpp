
/*
 * LadspaScanner.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <dirent.h>
#include <dlfcn.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

// a copy beside this file wins over the one of the system
#include "ladspa.h"

/****************************************************************
    LadspaScanner - find the LADSPA plugins on the system

    One library holds any number of plugins. Loading it runs
    foreign code, so every file is looked at in a child process:
    a crash or a hang takes down the child only.

    The id is "file.so:label".

    Search path: $LADSPA_PATH (colon separated), else
    ~/.ladspa and the ladspa folders below /usr/local/lib and /usr/lib
****************************************************************/

struct LadspaPluginInfo {
    std::string id;
    std::string name;
    std::string maker;
    std::string path;           // the .so file
    unsigned long unique_id = 0;
};

class LadspaScanner {
public:
    static std::vector<std::string> search_paths() {
        std::vector<std::string> paths;
        if (const char* env = std::getenv("LADSPA_PATH")) {
            const std::string s = env;
            for (size_t b = 0, e; b < s.size(); b = e + 1) {
                e = s.find(':', b);
                if (e == std::string::npos) e = s.size();
                if (e > b) paths.push_back(s.substr(b, e - b));
            }
            return paths;
        }
        if (const char* home = std::getenv("HOME"))
            paths.push_back(std::string(home) + "/.ladspa");
        for (const char* lib : {"/usr/local/lib", "/usr/local/lib64", "/usr/lib", "/usr/lib64",
                                "/usr/lib/x86_64-linux-gnu", "/usr/lib/aarch64-linux-gnu"})
            paths.push_back(std::string(lib) + "/ladspa");
        return paths;
    }

    // the libraries, of equal names only the first one
    static std::vector<std::string> find_files() {
        std::vector<std::string> files;
        std::set<std::string> names;
        for (const std::string& dir : search_paths()) {
            DIR* d = opendir(dir.c_str());
            if (!d) continue;
            std::vector<std::string> here;
            while (const dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                if (n.size() > 3 && n.compare(n.size() - 3, 3, ".so") == 0) here.push_back(n);
            }
            closedir(d);
            std::sort(here.begin(), here.end());
            for (const std::string& n : here)
                if (names.insert(n).second) files.push_back(dir + "/" + n);
        }
        return files;
    }

    std::vector<LadspaPluginInfo> scan() const {
        std::vector<LadspaPluginInfo> all;
        for (const std::string& f : find_files()) read_file(f, all);
        std::stable_sort(all.begin(), all.end(),
            [](const LadspaPluginInfo& a, const LadspaPluginInfo& b) { return a.name < b.name; });
        return all;
    }

    static std::string file_of(const std::string& path) { return path.substr(path.rfind('/') + 1); }

    // the plugins of one file, nothing for a file that is none
    static void read_file(const std::string& path, std::vector<LadspaPluginInfo>& out,
                          int timeout_ms = 10000) {
        int fd[2];
        if (pipe(fd) != 0) return;
        fflush(nullptr);                        // nothing buffered gets printed twice
        const pid_t pid = fork();
        if (pid == 0) {
            close(fd[0]);
            report(path, fd[1]);
            _exit(0);                           // no destructors of the application
        }
        close(fd[1]);
        if (pid < 0) { close(fd[0]); return; }

        std::string reply;
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        bool done = false;
        while (!done) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  end - std::chrono::steady_clock::now()).count();
            pollfd p{fd[0], POLLIN, 0};
            if (left <= 0 || poll(&p, 1, (int)left) <= 0) break;
            char buf[4096];
            const ssize_t n = read(fd[0], buf, sizeof(buf));
            if (n <= 0) break;
            reply.append(buf, n);
            done = reply.find("\x1e\n") != std::string::npos;      // the report is complete
        }
        close(fd[0]);
        kill(pid, SIGKILL);                     // a hanging or lingering child
        waitpid(pid, nullptr, 0);

        if (!done) {
            fprintf(stderr, "LadspaScanner: skipped \"%s\"\n", path.c_str());
            return;
        }
        // a line per plugin: label, name, maker, unique id
        for (size_t b = 0, e; (e = reply.find('\n', b)) != std::string::npos; b = e + 1) {
            std::vector<std::string> f;
            for (size_t s = b, x; s <= e; s = x + 1) {
                x = std::min(reply.find('\x1f', s), e);
                f.push_back(reply.substr(s, x - s));
            }
            if (f.size() != 4) continue;
            out.push_back({file_of(path) + ":" + f[0], f[1], f[2], path,
                           std::strtoul(f[3].c_str(), nullptr, 10)});
        }
    }

private:
    static std::string clean(const char* s) {
        std::string r = s ? s : "";
        for (char& c : r)
            if (c == '\n' || c == '\x1f' || c == '\x1e') c = ' ';
        return r;
    }

    // in the child process
    static void report(const std::string& path, int fd) {
        prctl(PR_SET_DUMPABLE, 0);              // a crash here needs no core dump
        for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL}) signal(sig, SIG_DFL);
        std::string s;
        if (void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL)) {
            auto fn = reinterpret_cast<LADSPA_Descriptor_Function>(dlsym(lib, "ladspa_descriptor"));
            for (unsigned long i = 0; fn && i < 4096; ++i) {
                const LADSPA_Descriptor* d = fn(i);
                if (!d) break;
                if (d->Label)
                    s += clean(d->Label) + "\x1f" + clean(d->Name) + "\x1f" + clean(d->Maker)
                         + "\x1f" + std::to_string(d->UniqueID) + "\n";
            }
        }
        s += "\x1e\n";
        for (size_t done = 0; done < s.size();) {
            const ssize_t n = write(fd, s.data() + done, s.size() - done);
            if (n <= 0) _exit(1);
            done += n;
        }
    }
};
