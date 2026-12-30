/*
 * Session.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "Json.h"
#include "PatchbayModel.h"

/****************************************************************
    Session.h - what a Luma session contains and how it is stored.

    A session is a directory:
        session.json          this data
        plugins/<name>/       the LV2 state of every plugin
                              (state.ttl and the files it refers to)
****************************************************************/

constexpr int SESSION_VERSION = 1;
constexpr const char* SESSION_FILE = "session.json";

struct SessionPlugin {
    std::string uri;            // plugin URI (LV2) or plugin id (CLAP)
    std::string name;           // instance name when it was saved, used to find it again
    std::string state;          // state directory, relative to the session directory
    bool gui = true;            // plugin GUI was visible
    bool has_window = false;    // position and size of the GUI window are known
    int  win_x = 0, win_y = 0, win_w = 0, win_h = 0;
    std::string layout{};           // channels "in/out", empty: the default of the plugin
    std::string format = "lv2"; // "lv2", "clap", "vst3", "vst2", "jsfx" or "ladspa"; a session without it holds LV2 plugins
    std::string path = "";      // CLAP: the .clap file, the id finds the plugin when it moved
};

struct SessionLink {
    std::string out;            // "client:port"
    std::string in;
};

struct SessionData {
    std::string engine;                     // "jack" or "internal"
    std::vector<SessionPlugin> plugins;
    std::vector<SessionLink> links;
    PbView patchbay;
};

// a path that stays inside the session directory
inline bool session_safe_relative(const std::string& p) {
    if (p.empty() || p[0] == '/' || p[0] == '\\') return false;
    size_t i = 0;
    while (i <= p.size()) {
        size_t j = p.find_first_of("/\\", i);
        if (j == std::string::npos) j = p.size();
        if (p.compare(i, j - i, "..") == 0) return false;
        i = j + 1;
    }
    return true;
}

// lilv links the files a plugin refers to into the state directory. A link
// would break when the session is moved to another computer: replace each by
// a copy of the file. What can't be copied (a link to nowhere, to a directory)
// is left as it is.
inline bool session_materialize_links(const std::filesystem::path& dir, std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<fs::path> links;
    for (auto it = fs::recursive_directory_iterator(dir, ec);
            !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_symlink(ec)) links.push_back(it->path());

    for (auto& link : links) {
        fs::path target = fs::canonical(link, ec);
        if (ec || !fs::is_regular_file(target, ec)) { ec.clear(); continue; }
        fs::path tmp = link;
        tmp += ".copy";
        fs::copy_file(target, tmp, fs::copy_options::overwrite_existing, ec);
        if (ec) { err = "can't copy " + target.string() + ": " + ec.message(); return false; }
        fs::remove(link, ec);
        fs::rename(tmp, link, ec);
        if (ec) { err = "can't replace " + link.string() + ": " + ec.message(); return false; }
    }
    return true;
}

inline Json session_to_json(const SessionData& d) {
    Json root = Json::object();
    root.set("luma_session", SESSION_VERSION);
    root.set("engine", d.engine);

    Json plugins = Json::array();
    for (auto& p : d.plugins) {
        Json o = Json::object();
        o.set("uri", p.uri);
        if (!p.layout.empty()) o.set("layout", p.layout);
        if (p.format != "lv2") o.set("format", p.format);   // LV2 sessions stay as they were
        if (!p.path.empty()) o.set("path", p.path);
        o.set("name", p.name);
        o.set("state", p.state);
        o.set("gui", p.gui);
        if (p.has_window) {
            Json win = Json::object();
            win.set("x", p.win_x);
            win.set("y", p.win_y);
            win.set("w", p.win_w);
            win.set("h", p.win_h);
            o.set("window", win);
        }
        plugins.push(o);
    }
    root.set("plugins", plugins);

    Json links = Json::array();
    for (auto& l : d.links) {
        Json o = Json::object();
        o.set("out", l.out);
        o.set("in", l.in);
        links.push(o);
    }
    root.set("links", links);

    Json pb = Json::object();
    pb.set("open", d.patchbay.open);
    pb.set("show_all", d.patchbay.show_all);
    pb.set("auto_fit", d.patchbay.auto_fit);
    pb.set("dock", d.patchbay.dock);
    pb.set("zoom", d.patchbay.zoom);
    pb.set("x", d.patchbay.x);
    pb.set("y", d.patchbay.y);
    Json nodes = Json::object();
    for (auto& n : d.patchbay.nodes) {
        Json pos = Json::array();
        pos.push(n.second.first);
        pos.push(n.second.second);
        nodes.set(n.first, pos);
    }
    pb.set("nodes", nodes);
    root.set("patchbay", pb);
    return root;
}

// false and a message when the file can't be used
inline bool session_from_json(const Json& root, SessionData& out, std::string& err) {
    if (!root.is_object()) { err = "not a Luma session file"; return false; }
    const Json* ver = root.find("luma_session");
    if (!ver || !ver->is_number()) { err = "not a Luma session file"; return false; }
    if (ver->num() > SESSION_VERSION) {
        err = "the session was saved by a newer version of Luma";
        return false;
    }

    SessionData d;
    d.engine = root.get_str("engine");

    if (const Json* pl = root.find("plugins")) {
        if (!pl->is_array()) { err = "\"plugins\" is not a list"; return false; }
        for (auto& e : pl->items()) {
            SessionPlugin p;
            p.uri   = e.get_str("uri");
            p.format = e.get_str("format");
            p.layout = e.get_str("layout");
            if (p.format.empty()) p.format = "lv2";
            p.path  = e.get_str("path");
            p.name  = e.get_str("name");
            p.state = e.get_str("state");
            p.gui   = e.get_bool("gui", true);
            if (const Json* win = e.find("window")) {
                double x = win->get_num("x", 0), y = win->get_num("y", 0);
                double w = win->get_num("w", 0), h = win->get_num("h", 0);
                // a damaged or hand written value must not make a window unusable
                if (w >= 50 && w <= 16384 && h >= 50 && h <= 16384 &&
                        x >= -32768 && x <= 32767 && y >= -32768 && y <= 32767) {
                    p.has_window = true;
                    p.win_x = (int)x; p.win_y = (int)y;
                    p.win_w = (int)w; p.win_h = (int)h;
                }
            }
            if (p.uri.empty()) { err = "a plugin without \"uri\""; return false; }
            if (!p.state.empty() && !session_safe_relative(p.state)) {
                err = "unsafe state path \"" + p.state + "\"";
                return false;
            }
            d.plugins.push_back(p);
        }
    }

    if (const Json* li = root.find("links")) {
        if (!li->is_array()) { err = "\"links\" is not a list"; return false; }
        for (auto& e : li->items()) {
            SessionLink l;
            l.out = e.get_str("out");
            l.in  = e.get_str("in");
            if (!l.out.empty() && !l.in.empty()) d.links.push_back(l);
        }
    }

    if (const Json* pb = root.find("patchbay")) {
        d.patchbay.open     = pb->get_bool("open", false);
        d.patchbay.show_all = pb->get_bool("show_all", false);
        d.patchbay.auto_fit = pb->get_bool("auto_fit", true);
        d.patchbay.dock     = pb->get_bool("dock", true);
        d.patchbay.zoom     = pb->get_num("zoom", 1.0);
        d.patchbay.x        = pb->get_num("x", 0);
        d.patchbay.y        = pb->get_num("y", 0);
        if (!(d.patchbay.zoom >= 0.2 && d.patchbay.zoom <= 3.0)) d.patchbay.zoom = 1.0;
        if (const Json* nodes = pb->find("nodes")) {
            for (auto& kv : nodes->members()) {
                const auto& pos = kv.second.items();
                if (kv.second.is_array() && pos.size() == 2 && pos[0].is_number() && pos[1].is_number())
                    d.patchbay.nodes[kv.first] = {pos[0].num(), pos[1].num()};
            }
        }
    }
    out = std::move(d);
    return true;
}
