
/*
 * JsfxScanner.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

/****************************************************************
    JsfxScanner - find JSFX effects. They are text files, often
        without extension, with a "desc:" line in the header.

    The roots are the folders in LUMA_JSFX_PATH (':' separated),
    else the usual places below. A root is the "Effects" folder of
    REAPER, its "Data" folder is expected beside it.
****************************************************************/

struct JsfxPluginInfo {
    std::string id;       // the path below the root
    std::string name;     // the desc: line
    std::string path;     // the file
    std::string root;     // the root it was found in, the import root
    std::string author;
    std::string tags;
};

class JsfxScanner {
public:
    static std::vector<std::string> roots() {
        std::vector<std::string> r;
        if (const char* env = std::getenv("LUMA_JSFX_PATH")) {
            std::stringstream ss(env);
            for (std::string p; std::getline(ss, p, ':');)
                if (!p.empty()) r.push_back(p);
            return r;
        }
        if (const char* home = std::getenv("HOME")) {
            r.push_back(std::string(home) + "/.config/REAPER/Effects");
            r.push_back(std::string(home) + "/.jsfx");
        }
        r.push_back("/usr/local/share/jsfx");
        r.push_back("/usr/share/jsfx");
        return r;
    }

    std::vector<JsfxPluginInfo> scan() const {
        namespace fs = std::filesystem;
        std::vector<JsfxPluginInfo> out;
        for (const std::string& root : roots()) {
            std::error_code ec;
            fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
            for (; !ec && it != end; it.increment(ec)) {
                std::error_code fec;
                if (!it->is_regular_file(fec)) continue;
                const std::string ext = it->path().extension().string();
                // "name v1.2" has an "extension" too, so only skip the known other files
                if (is_other(ext)) continue;
                JsfxPluginInfo info;
                if (!read_header(it->path().string(), info)) continue;
                info.path = it->path().string();
                info.root = root;
                info.id = it->path().lexically_relative(root).generic_string();
                out.push_back(std::move(info));
            }
        }
        std::sort(out.begin(), out.end(), [](const JsfxPluginInfo& a, const JsfxPluginInfo& b) {
            return a.name < b.name;
        });
        return out;
    }

    // name, author and tags of a file, false when it is no JSFX effect
    static bool read_header(const std::string& path, JsfxPluginInfo& info) {
        std::ifstream f(path, std::ios::binary);
        std::string line;
        char c;
        // only the header: up to the first section, never a whole binary file
        for (size_t total = 0; f && total < 65536;) {
            line.clear();
            while (total++ < 65536 && f.get(c) && c != '\n') {
                if (c == '\0') return false;
                if (c != '\r') line += c;
            }
            if (!line.empty() && line[0] == '@') break;
            auto value = [&line](const char* key, std::string& v) {
                const size_t n = std::string(key).size();
                if (line.compare(0, n, key) != 0) return;
                const size_t p = line.find_first_not_of(" \t", n);
                if (p != std::string::npos && v.empty()) v = line.substr(p);
            };
            value("desc:", info.name);
            value("author:", info.author);
            value("//author:", info.author);
            value("tags:", info.tags);
            value("//tags:", info.tags);
        }
        return !info.name.empty();
    }

private:
    static bool is_other(std::string ext) {
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        for (const char* e : {".jsfx-inc", ".wav", ".flac", ".ogg", ".mp3", ".png", ".jpg", ".gif",
                              ".bmp", ".rpl", ".ini", ".md", ".zip", ".lua", ".eel", ".bak"})
            if (ext == e) return true;
        return false;
    }
};
