
/*
 * Vst2Scanner.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "Vst2Api.hpp"

/****************************************************************
    Vst2Scanner - find the VST2 plugins on the system

    A VST2 plugin is a shared library with the symbol "VSTPluginMain"
    (or "main"). It tells nothing without an instance, so the scan
    creates one of each. That runs foreign code, not all of it is a
    plugin, so every file is looked at in a child process: a crash or a
    hang takes down the child only. Programs (with an ELF interpreter,
    like the bridges of Carla) are skipped. Shell plugins (many plugins
    in one file) are not listed.

    The id is the unique id of the plugin and the name of the file:
    unique ids are not unique in the wild.

    Search path: $VST_PATH (colon separated), else
    ~/.vst, /usr/lib/vst, /usr/local/lib/vst
****************************************************************/

struct Vst2PluginInfo {
    std::string id;
    std::string name;
    std::string vendor;
    std::string path;           // the .so file
    bool synth = false;
};

class Vst2Scanner {
public:
    static std::vector<std::string> search_paths() {
        std::vector<std::string> paths;
        if (const char* env = std::getenv("VST_PATH")) {
            std::string s = env;
            for (size_t b = 0, e; b < s.size(); b = e + 1) {
                e = s.find(':', b);
                if (e == std::string::npos) e = s.size();
                if (e > b) paths.push_back(s.substr(b, e - b));
            }
        } else {
            if (const char* home = std::getenv("HOME"))
                paths.push_back(std::string(home) + "/.vst");
            paths.push_back("/usr/lib/vst");
            paths.push_back("/usr/local/lib/vst");
        }
        return paths;
    }

    std::vector<Vst2PluginInfo> scan() const { return scan(search_paths()); }

    std::vector<Vst2PluginInfo> scan(const std::vector<std::string>& dirs) const {
        std::vector<std::string> files;
        std::set<std::string> seen;
        for (const std::string& d : dirs) find_files(d, files, seen, 0);
        std::vector<Vst2PluginInfo> all;
        for (const std::string& f : files) read_file(f, all);
        std::stable_sort(all.begin(), all.end(),
            [](const Vst2PluginInfo& a, const Vst2PluginInfo& b) { return a.name < b.name; });
        return all;
    }

    static std::string make_id(int32_t unique_id, const std::string& path) {
        std::string stem = path.substr(path.rfind('/') + 1);
        stem = stem.substr(0, stem.rfind('.'));
        char hex[16];
        snprintf(hex, sizeof(hex), "%08x", (unsigned)unique_id);
        return std::string(hex) + ":" + stem;
    }

    static vst2::Entry entry_of(void* lib) {
        void* s = dlsym(lib, "VSTPluginMain");
        if (!s) s = dlsym(lib, "main");
        return reinterpret_cast<vst2::Entry>(s);
    }

    // the plugin of one file, nothing for a file that is none
    static void read_file(const std::string& path, std::vector<Vst2PluginInfo>& out,
                          int timeout_ms = 10000) {
        if (is_program(path)) return;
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
            char buf[1024];
            const ssize_t n = read(fd[0], buf, sizeof(buf));
            if (n <= 0) done = true;
            else reply.append(buf, n);
            if (reply.find('\n') != std::string::npos) done = true;   // the report is complete
        }
        close(fd[0]);
        kill(pid, SIGKILL);                     // a hanging or lingering child
        waitpid(pid, nullptr, 0);

        // id, name, vendor, synth
        std::vector<std::string> f;
        for (size_t b = 0, e; (e = reply.find_first_of("\x1f\n", b)) != std::string::npos; b = e + 1)
            f.push_back(reply.substr(b, e - b));
        if (f.size() == 4) out.push_back({f[0], f[1], f[2], path, f[3] == "1"});
        else if (!done || reply.empty())
            fprintf(stderr, "Vst2Scanner: skipped \"%s\"%s\n", path.c_str(), done ? "" : " (no answer)");
    }

    // in the child process
    static void report(const std::string& path, int fd) {
        prctl(PR_SET_DUMPABLE, 0);              // a crash here needs no core dump
        for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL}) signal(sig, SIG_DFL);
        std::vector<Vst2PluginInfo> found;
        read_here(path, found);
        std::string s = "none\n";              // a readable file without a plugin
        if (!found.empty()) {
            const Vst2PluginInfo& p = found.front();
            s = clean(p.id) + "\x1f" + clean(p.name) + "\x1f" + clean(p.vendor)
                + "\x1f" + (p.synth ? "1" : "0") + "\n";
        }
        if (write(fd, s.data(), s.size()) < 0) _exit(1);
    }

    // an executable: it asks for a program interpreter
    static bool is_program(const std::string& path) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        ElfW(Ehdr) eh;
        bool program = false;
        if (fread(&eh, sizeof(eh), 1, f) == 1 && !memcmp(eh.e_ident, ELFMAG, SELFMAG)
                && fseek(f, (long)eh.e_phoff, SEEK_SET) == 0) {
            ElfW(Phdr) ph;
            for (int i = 0; i < eh.e_phnum && !program && fread(&ph, sizeof(ph), 1, f) == 1; ++i)
                program = ph.p_type == PT_INTERP;
        }
        fclose(f);
        return program;
    }

    static void read_here(const std::string& path, std::vector<Vst2PluginInfo>& out) {
        void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!lib) return;
        const vst2::Entry entry = entry_of(lib);
        AEffect* fx = entry ? entry(&scan_callback) : nullptr;
        if (fx && fx->magic == kEffectMagic && fx->dispatcher) {
            fx->dispatcher(fx, effOpen, 0, 0, nullptr, 0.0f);
            if (fx->dispatcher(fx, effGetPlugCategory, 0, 0, nullptr, 0.0f) != kPlugCategShell) {
                Vst2PluginInfo p;
                p.id = make_id(fx->uniqueID, path);
                p.name = text(fx, effGetEffectName);
                if (p.name.empty()) p.name = p.id.substr(9);
                p.vendor = text(fx, effGetVendorString);
                p.path = path;
                p.synth = (fx->flags & effFlagsIsSynth) != 0;
                out.push_back(p);
            }
            fx->dispatcher(fx, effClose, 0, 0, nullptr, 0.0f);
        }
        dlclose(lib);
    }

private:
    static std::string clean(std::string s) {
        for (char& c : s)
            if (c == '\n' || c == '\x1f') c = ' ';
        return s;
    }

    static intptr_t scan_callback(AEffect*, int32_t op, int32_t, intptr_t, void*, float) {
        return op == audioMasterVersion ? 2400 : 0;
    }

    static std::string text(AEffect* fx, int op) {
        char buf[256] = {0};            // many plugins write more than the spec allows
        fx->dispatcher(fx, op, 0, 0, buf, 0.0f);
        buf[255] = 0;
        return buf;
    }

    static void find_files(const std::string& dir, std::vector<std::string>& files,
                           std::set<std::string>& seen, int depth) {
        if (depth > 4) return;
        char* real = realpath(dir.c_str(), nullptr);
        if (!real) return;
        const std::string key = real;
        free(real);
        if (!seen.insert(key).second) return;
        DIR* d = opendir(key.c_str());
        if (!d) return;
        while (const dirent* e = readdir(d)) {
            const std::string name = e->d_name;
            if (name == "." || name == "..") continue;
            const std::string full = key + "/" + name;
            struct stat st;
            if (stat(full.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) find_files(full, files, seen, depth + 1);
            else if (S_ISREG(st.st_mode) && name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0)
                files.push_back(full);
        }
        closedir(d);
    }
};
