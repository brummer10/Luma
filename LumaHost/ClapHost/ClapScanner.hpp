
/*
 * ClapScanner.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "ModuleLoaded.hpp"
#include <clap/clap.h>

#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

/****************************************************************
    ClapScanner - find the CLAP plugins on the system

    A CLAP plugin is a shared library (*.clap) with the symbol
    "clap_entry". The descriptors (id, name, vendor ...) are
    readable without an instance, the ports are not: the audio
    and note ports exist only on an initialized instance.

    Search path: $CLAP_PATH (colon separated), else
    ~/.clap, /usr/lib/clap, /usr/local/lib/clap
****************************************************************/

// what the descriptor of a plugin says
struct ClapPluginInfo {
    std::string id;             // unique id, e.g. "com.example.plugin"
    std::string name;
    std::string vendor;
    std::string version;
    std::string description;
    std::vector<std::string> features;   // "audio-effect", "instrument", "reverb" ...
    std::string path;           // the .clap file
    uint32_t index = 0;         // index of the plugin in the file
};

class ClapScanner {
public:
    // the directories to search
    static std::vector<std::string> search_paths() {
        std::vector<std::string> paths;
        if (const char* env = std::getenv("CLAP_PATH")) {
            std::string s = env;
            size_t b = 0;
            while (b <= s.size()) {
                size_t e = s.find(':', b);
                if (e == std::string::npos) e = s.size();
                if (e > b) paths.push_back(s.substr(b, e - b));
                b = e + 1;
            }
        } else {
            if (const char* home = std::getenv("HOME"))
                paths.push_back(std::string(home) + "/.clap");
            paths.push_back("/usr/lib/clap");
            paths.push_back("/usr/local/lib/clap");
        }
        return paths;
    }

    // all plugins in the search path, sorted by name
    std::vector<ClapPluginInfo> scan() const {
        return scan(search_paths());
    }

    std::vector<ClapPluginInfo> scan(const std::vector<std::string>& dirs) const {
        std::vector<std::string> files;
        std::set<std::string> seen;                  // a directory can be listed twice
        for (const std::string& d : dirs) find_files(d, files, seen, 0);

        std::vector<ClapPluginInfo> all;
        for (const std::string& f : files) read_file(f, all);

        std::stable_sort(all.begin(), all.end(),
            [](const ClapPluginInfo& a, const ClapPluginInfo& b) {
                return lower(a.name) < lower(b.name);
            });
        return all;
    }

    // the plugins of one file; a file that is no CLAP plugin gives nothing
    static void read_file(const std::string& path, std::vector<ClapPluginInfo>& out) {
        const bool loaded = module_loaded(path);
        void* lib = dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (!lib) return;
        auto* entry = (const clap_plugin_entry_t*)dlsym(lib, "clap_entry");
        if (!entry || !entry->init || !entry->init(path.c_str())) {
            dlclose(lib);
            return;
        }
        if (auto* fac = (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID)) {
            const uint32_t n = fac->get_plugin_count(fac);
            for (uint32_t i = 0; i < n; ++i) {
                const clap_plugin_descriptor_t* d = fac->get_plugin_descriptor(fac, i);
                if (!d || !d->id || !d->name) continue;
                ClapPluginInfo p;
                p.id = d->id;
                p.name = d->name;
                p.vendor = text(d->vendor);
                p.version = text(d->version);
                p.description = text(d->description);
                if (d->features)
                    for (const char* const* f = d->features; *f; ++f) p.features.push_back(*f);
                p.path = path;
                p.index = i;
                out.push_back(p);
            }
        }
        if (!loaded) entry->deinit();
        dlclose(lib);
    }

private:
    static std::string text(const char* s) { return s ? s : ""; }

    static std::string lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        return s;
    }

    static bool ends_with(const std::string& s, const char* suffix) {
        const std::string x = suffix;
        return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0;
    }

    // *.clap files below dir, subdirectories included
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
            else if (S_ISREG(st.st_mode) && ends_with(name, ".clap")) files.push_back(full);
        }
        closedir(d);
    }
};
