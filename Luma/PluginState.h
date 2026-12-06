
/*
 * PluginState.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

/****************************************************************
    PluginState.h - a session directory as one block of bytes: the
        state of the plugin, which a host stores in its project.

        A session is a directory (session.json, the states of the
        plugins and the files they keep there). The block is
          "LUMASESS1\n" { u32 length of the path, path,
                          u64 size of the file, the bytes } ...
        Little endian, the paths are relative to the session.
****************************************************************/

namespace pluginstate {

static constexpr const char* MAGIC = "LUMASESS1\n";

inline void put32(std::string& s, uint32_t v) {
    for (int i = 0; i < 4; ++i) s.push_back((char)((v >> (8 * i)) & 0xff));
}
inline void put64(std::string& s, uint64_t v) {
    for (int i = 0; i < 8; ++i) s.push_back((char)((v >> (8 * i)) & 0xff));
}
inline uint64_t get_le(const std::string& s, size_t pos, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; ++i) v |= (uint64_t)(unsigned char)s[pos + i] << (8 * i);
    return v;
}

// all files below dir
inline bool pack(const std::filesystem::path& dir, std::string& out, std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    out = MAGIC;
    fs::recursive_directory_iterator it(dir, ec), end;
    if (ec) { err = "can't read " + dir.string() + ": " + ec.message(); return false; }
    for (; it != end; it.increment(ec)) {
        if (ec) { err = ec.message(); return false; }
        if (!it->is_regular_file(ec)) continue;
        std::string rel = fs::relative(it->path(), dir, ec).generic_string();
        std::ifstream f(it->path(), std::ios::binary);
        if (ec || !f) { err = "can't read " + it->path().string(); return false; }
        std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        put32(out, (uint32_t)rel.size());
        out += rel;
        put64(out, (uint64_t)data.size());
        out += data;
    }
    return true;
}

// A path of a file in the block must stay in the directory: relative, no ".."
inline bool safe_path(const std::string& rel) {
    if (rel.empty() || rel[0] == '/' || rel.find('\0') != std::string::npos) return false;
    std::filesystem::path p(rel);
    if (p.is_absolute() || p.has_root_name()) return false;
    for (const auto& part : p)
        if (part == "..") return false;
    return true;
}

// the files of the block into dir
inline bool unpack(const std::string& blob, const std::filesystem::path& dir, std::string& err) {
    namespace fs = std::filesystem;
    const size_t ml = std::char_traits<char>::length(MAGIC);
    if (blob.size() < ml || blob.compare(0, ml, MAGIC) != 0) { err = "not a Luma session"; return false; }
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) { err = "can't create " + dir.string() + ": " + ec.message(); return false; }
    size_t pos = ml;
    while (pos < blob.size()) {
        if (blob.size() - pos < 4) { err = "the session is cut off"; return false; }
        uint64_t pl = get_le(blob, pos, 4); pos += 4;
        if (pl > blob.size() - pos || blob.size() - pos - pl < 8) { err = "the session is cut off"; return false; }
        std::string rel = blob.substr(pos, (size_t)pl); pos += (size_t)pl;
        uint64_t sz = get_le(blob, pos, 8); pos += 8;
        if (sz > blob.size() - pos) { err = "the session is cut off"; return false; }
        if (!safe_path(rel)) { err = "unsafe path in the session: " + rel; return false; }
        fs::path target = dir / rel;
        fs::create_directories(target.parent_path(), ec);
        std::ofstream f(target, std::ios::binary | std::ios::trunc);
        if (!f) { err = "can't write " + target.string(); return false; }
        f.write(blob.data() + pos, (std::streamsize)sz);
        if (!f) { err = "can't write " + target.string(); return false; }
        pos += (size_t)sz;
    }
    return true;
}

} // namespace pluginstate
