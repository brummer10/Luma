
/*
 * Vst3Scanner.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "travesty/factory.h"

#include "ModuleLoaded.hpp"
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

/****************************************************************
    Vst3Scanner - find the VST3 plugins on the system

    A VST3 plugin on Linux is a bundle: Foo.vst3/Contents/<arch>-linux/Foo.so
    (a single file Foo.vst3 is found too). The library has ModuleEntry,
    GetPluginFactory and ModuleExit. The factory lists the classes: the
    ones of the category "Audio Module Class" are the plugins.

    Search path: $VST3_PATH (colon separated), else
    ~/.vst3, /usr/lib/vst3, /usr/local/lib/vst3
****************************************************************/

struct Vst3PluginInfo {
    std::string id;             // the class id: 32 hex digits, the bytes of the TUID
    std::string name;
    std::string vendor;
    std::string version;
    std::string categories;     // sub categories, e.g. "Fx|Reverb" or "Instrument|Synth"
    std::string path;           // the bundle (or the file)
    uint32_t index = 0;         // index of the class in the factory
};

class Vst3Scanner {
public:
    static std::vector<std::string> search_paths() {
        std::vector<std::string> paths;
        if (const char* env = std::getenv("VST3_PATH")) {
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
                paths.push_back(std::string(home) + "/.vst3");
            paths.push_back("/usr/lib/vst3");
            paths.push_back("/usr/local/lib/vst3");
        }
        return paths;
    }

    std::vector<Vst3PluginInfo> scan() const { return scan(search_paths()); }

    std::vector<Vst3PluginInfo> scan(const std::vector<std::string>& dirs) const {
        std::vector<std::string> bundles;
        std::set<std::string> seen;
        for (const std::string& d : dirs) find_bundles(d, bundles, seen, 0);

        std::vector<Vst3PluginInfo> all;
        for (const std::string& b : bundles) read_bundle(b, all);

        std::stable_sort(all.begin(), all.end(),
            [](const Vst3PluginInfo& a, const Vst3PluginInfo& b) { return lower(a.name) < lower(b.name); });
        return all;
    }

    // the plugins of one bundle; nothing for something that is no VST3 plugin
    static void read_bundle(const std::string& bundle, std::vector<Vst3PluginInfo>& out) {
        const std::string file = module_file(bundle);
        if (file.empty()) return;
        const bool loaded = module_loaded(file);
        void* lib = dlopen(file.c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (!lib) return;
        typedef bool (*EntryFn)(void*);
        typedef bool (*ExitFn)();
        typedef void* (*FactoryFn)();
        auto entry   = reinterpret_cast<EntryFn>(dlsym(lib, "ModuleEntry"));
        auto exitfn  = reinterpret_cast<ExitFn>(dlsym(lib, "ModuleExit"));
        auto factory = reinterpret_cast<FactoryFn>(dlsym(lib, "GetPluginFactory"));
        if (!factory || (entry && !entry(lib))) {
            dlclose(lib);
            return;
        }
        if (v3_plugin_factory** fac = static_cast<v3_plugin_factory**>(factory())) {
            // v2 has the vendor, the version and the sub categories
            v3_plugin_factory_2** fac2 = nullptr;
            v3_cpp_obj_query_interface(fac, v3_plugin_factory_2_iid, &fac2);
            const int32_t n = v3_cpp_obj(fac)->num_classes(fac);
            for (int32_t i = 0; i < n; ++i) {
                Vst3PluginInfo p;
                v3_class_info_2 i2;
                std::memset(&i2, 0, sizeof(i2));
                if (fac2 && v3_cpp_obj(fac2)->get_class_info_2(fac2, i, &i2) == V3_OK) {
                    if (std::strcmp(i2.category, "Audio Module Class") != 0) continue;
                    p.id = hex(i2.class_id);
                    p.name = str(i2.name, sizeof(i2.name));
                    p.vendor = str(i2.vendor, sizeof(i2.vendor));
                    p.version = str(i2.version, sizeof(i2.version));
                    p.categories = str(i2.sub_categories, sizeof(i2.sub_categories));
                } else {
                    v3_class_info i1;
                    std::memset(&i1, 0, sizeof(i1));
                    if (v3_cpp_obj(fac)->get_class_info(fac, i, &i1) != V3_OK) continue;
                    if (std::strcmp(i1.category, "Audio Module Class") != 0) continue;
                    p.id = hex(i1.class_id);
                    p.name = str(i1.name, sizeof(i1.name));
                }
                p.path = bundle;
                p.index = (uint32_t)i;
                out.push_back(std::move(p));
            }
            if (fac2) v3_cpp_obj_unref(fac2);
            v3_cpp_obj_unref(fac);
        }
        if (exitfn && !loaded) exitfn();
        dlclose(lib);
    }

    // the library inside a bundle ("" when there is none)
    static std::string module_file(const std::string& bundle) {
        struct stat st;
        if (stat(bundle.c_str(), &st) != 0) return "";
        if (S_ISREG(st.st_mode)) return bundle;                  // a single file
        if (!S_ISDIR(st.st_mode)) return "";
        const std::string dir = bundle + "/Contents/" + arch() + "-linux";
        std::string base = bundle.substr(bundle.rfind('/') == std::string::npos ? 0 : bundle.rfind('/') + 1);
        if (base.size() > 5 && base.compare(base.size() - 5, 5, ".vst3") == 0) base.resize(base.size() - 5);
        const std::string expected = dir + "/" + base + ".so";
        if (stat(expected.c_str(), &st) == 0) return expected;
        // the library has another name: the first .so in the directory
        if (DIR* d = opendir(dir.c_str())) {
            std::string found;
            while (const dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                if (n.size() > 3 && n.compare(n.size() - 3, 3, ".so") == 0) { found = dir + "/" + n; break; }
            }
            closedir(d);
            return found;
        }
        return "";
    }

    // the class id as the 32 hex digits, and back
    static std::string hex(const v3_tuid id) {
        static const char* d = "0123456789ABCDEF";
        std::string s;
        for (int i = 0; i < 16; ++i) { s += d[id[i] >> 4]; s += d[id[i] & 15]; }
        return s;
    }

    static bool from_hex(const std::string& s, v3_tuid id) {
        if (s.size() != 32) return false;
        for (int i = 0; i < 16; ++i) {
            int v[2];
            for (int k = 0; k < 2; ++k) {
                const char c = s[i * 2 + k];
                if (c >= '0' && c <= '9') v[k] = c - '0';
                else if (c >= 'A' && c <= 'F') v[k] = c - 'A' + 10;
                else if (c >= 'a' && c <= 'f') v[k] = c - 'a' + 10;
                else return false;
            }
            id[i] = (uint8_t)(v[0] * 16 + v[1]);
        }
        return true;
    }

private:
    static const char* arch() {
#if defined(__x86_64__)
        return "x86_64";
#elif defined(__aarch64__)
        return "aarch64";
#elif defined(__i386__)
        return "i386";
#elif defined(__arm__)
        return "arm";
#else
        return "unknown";
#endif
    }

    static std::string str(const char* s, size_t max) {
        size_t n = 0;
        while (n < max && s[n]) ++n;
        return std::string(s, n);
    }

    static std::string lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        return s;
    }

    static bool ends_with(const std::string& s, const char* suffix) {
        const std::string x = suffix;
        return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0;
    }

    // the *.vst3 bundles (and files) below dir; no search inside a bundle
    static void find_bundles(const std::string& dir, std::vector<std::string>& out,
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
            if (ends_with(name, ".vst3")) out.push_back(full);
            else if (S_ISDIR(st.st_mode)) find_bundles(full, out, seen, depth + 1);
        }
        closedir(d);
    }
};
