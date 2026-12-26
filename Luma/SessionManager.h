/*
 * SessionManager.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <chrono>
#include <thread>
#include <unistd.h>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "HostActions.hpp"
#include "PatchbayModel.h"
#include "Session.h"

/****************************************************************
    SessionManager.h - save and restore a Luma session

    Saves
      - every running plugin with its complete LV2 state
      - the connections of the graph
      - the view of the patchbay
    Restores by loading the plugins again, restoring their state,
    and connecting them. The names of the plugin instances are
    assigned again when they are loaded, they are mapped from the
    saved names to the new ones, so connections and node positions
    find their plugin again.

    The application provides what depends on the GUI or the
    engine through the hooks below.
****************************************************************/

class SessionManager {
public:
    // the plugin saves and loads in a directory of its own, not the one of the user
    void forget_path() { path_.clear(); }

    // the registry of the plugins that belong to this session
    HostActions* actions = &HostActions::global();

    // load a plugin and return the name of its instance, "" on failure.
    // p.gui == false: create the GUI without showing it;
    // p.has_window: position and size of the GUI window
    std::function<std::string(const SessionPlugin& p)> load_plugin;
    // the patchbay model, to read and make the connections (may return null)
    std::function<IPatchbayModel*()> model;
    std::function<PbView()> get_view;
    std::function<void(const PbView&)> set_view;
    // true while a session is loaded (plugins are closed and opened again)
    std::function<void(bool)> busy;

    std::string engine = "jack";        // written to the session, "jack" or "internal"
    bool copy_files = true;             // copy files the plugins refer to into the session

    // the directory of the session that was loaded or saved last
    const std::string& path() const { return path_; }

    /************************************************************
        save
    ************************************************************/

    bool save(const std::string& dir_in, std::string& err) {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path dir = fs::absolute(dir_in, ec);
        if (ec || dir.empty()) { err = "invalid path"; return false; }

        // never fill (and later replace parts of) a directory that is not ours
        if (fs::exists(dir, ec)) {
            if (!fs::is_directory(dir, ec)) { err = dir.string() + " is not a directory"; return false; }
            if (!fs::exists(dir / SESSION_FILE, ec) && !fs::is_empty(dir, ec)) {
                err = dir.string() + " is not empty and not a Luma session";
                return false;
            }
        }
        fs::create_directories(dir, ec);
        if (ec) { err = "can't create " + dir.string() + ": " + ec.message(); return false; }

        // the new states are written next to the old ones. A plugin may refer to a
        // file in the old state directory, it must exist until it is copied.
        fs::path fresh = dir / "plugins.new";
        fs::remove_all(fresh, ec);
        fs::create_directories(fresh, ec);
        if (ec) { err = "can't create " + fresh.string() + ": " + ec.message(); return false; }

        SessionData d;
        d.engine = engine;
        std::set<std::string> used;
        for (const std::string& name : actions->names()) {
            std::string sub = unique_dir_name(name, used);
            fs::path sd = fresh / sub;
            if (!actions->save_state(name, sd.string())) {
                err = "can't save the state of \"" + name + "\"";
                fs::remove_all(fresh, ec);
                return false;
            }
            if (copy_files && !session_materialize_links(sd, err)) {
                fs::remove_all(fresh, ec);
                return false;
            }
            SessionPlugin p;
            p.uri   = actions->uri(name);
            p.format = actions->format(name);
            p.path  = actions->path(name);
            p.name  = name;
            p.layout = actions->layout(name);
            p.state = "plugins/" + sub;
            p.gui   = actions->ui_state(name) != 0;
            p.has_window = actions->ui_geometry(name, p.win_x, p.win_y, p.win_w, p.win_h);
            d.plugins.push_back(p);
        }

        d.links = collect_links();
        if (get_view) d.patchbay = get_view();

        // session file: write completely, then move in place
        fs::path tmp = dir / (std::string(SESSION_FILE) + ".tmp");
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            f << session_to_json(d).dump();
            f.flush();
            if (!f) { err = "can't write " + tmp.string(); fs::remove_all(fresh, ec); return false; }
        }

        fs::path plugins = dir / "plugins", old = dir / "plugins.old";
        fs::remove_all(old, ec);
        if (fs::exists(plugins, ec)) fs::rename(plugins, old, ec);
        if (ec) { err = "can't replace " + plugins.string() + ": " + ec.message(); fs::remove_all(fresh, ec); return false; }
        fs::rename(fresh, plugins, ec);
        if (ec) {
            err = "can't move " + fresh.string() + ": " + ec.message();
            std::error_code ec2;
            if (fs::exists(old, ec2)) fs::rename(old, plugins, ec2);   // put the old state back
            return false;
        }
        fs::rename(tmp, dir / SESSION_FILE, ec);
        if (ec) { err = "can't write " + (dir / SESSION_FILE).string() + ": " + ec.message(); return false; }
        fs::remove_all(old, ec);

        path_ = dir.string();
        return true;
    }

    /************************************************************
        load
    ************************************************************/

    // The running plugins are closed first. Problems that leave the rest of
    // the session usable (a missing plugin, a connection that can't be made)
    // are reported in warnings.
    bool load(const std::string& dir_in, std::vector<std::string>& warnings, std::string& err) {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path dir = fs::absolute(dir_in, ec);
        fs::path file = dir / SESSION_FILE;
        std::ifstream f(file, std::ios::binary);
        if (!f) { err = "no " + std::string(SESSION_FILE) + " in " + dir.string(); return false; }
        std::stringstream ss;
        ss << f.rdbuf();

        Json j;
        SessionData d;
        std::string perr;
        if (!Json::parse(ss.str(), j, perr)) { err = "can't read " + file.string() + ": " + perr; return false; }
        if (!session_from_json(j, d, perr)) { err = file.string() + ": " + perr; return false; }
        if (!load_plugin) { err = "can't load plugins"; return false; }

        Busy busy_guard(*this);
        if (!d.engine.empty() && d.engine != engine)
            warnings.push_back("saved with the " + d.engine + " engine, running with the " + engine + " engine");

        actions->close_all();
        if (!actions->wait_empty(10000)) { err = "the running plugins did not close"; return false; }

        std::map<std::string, std::string> renamed;     // saved name -> name of the new instance
        std::set<std::string> saved_names;
        for (auto& p : d.plugins) saved_names.insert(p.name);

        for (auto& p : d.plugins) {
            std::string n = load_plugin(p);
            if (n.empty() || actions->uri(n).empty()) {
                warnings.push_back("can't load \"" + p.name + "\" (" + p.uri + (p.format != "lv2" ? ", " + p.format : "") + ")");
                continue;
            }
            renamed[p.name] = n;
            if (!p.state.empty() && !actions->restore_state(n, (dir / p.state).string()))
                warnings.push_back("the state of \"" + p.name + "\" was not restored");
        }

        // connections
        IPatchbayModel* m = model ? model() : nullptr;
        if (m && m->is_open()) {
            for (auto& l : d.links) {
                std::string out, in;
                if (!translate(l.out, renamed, saved_names, out) ||
                    !translate(l.in,  renamed, saved_names, in)) continue;   // plugin is missing
                if (!m->connect(out, in))
                    warnings.push_back("can't connect " + out + " to " + in);
            }
        } else if (!d.links.empty()) {
            warnings.push_back("the connections were not restored, the graph is not available");
        }

        // view of the patchbay, for the nodes under their new names
        if (set_view) {
            PbView v = d.patchbay;
            v.nodes.clear();
            for (auto& n : d.patchbay.nodes) {
                auto it = renamed.find(n.first);
                if (it != renamed.end()) v.nodes[it->second] = n.second;
                else if (!saved_names.count(n.first)) v.nodes[n.first] = n.second;   // system nodes
            }
            set_view(v);
        }

        path_ = dir.string();
        return true;
    }

    /************************************************************
        another channel layout
    ************************************************************/

    // Load a running plugin again with another layout. State, node position
    // and connections stay, ports are matched by their number.
    bool change_layout(const std::string& name, const std::string& layout, std::string& err) {
        namespace fs = std::filesystem;
        if (!actions || !load_plugin || actions->uri(name).empty()) { err = "no such plugin"; return false; }
        const std::string before = actions->layout(name);
        if (layout == before) return true;

        std::error_code ec;
        const fs::path tmp = fs::temp_directory_path(ec) / ("luma-layout-" + std::to_string(getpid()));
        fs::remove_all(tmp, ec);
        SessionPlugin p;
        p.uri = actions->uri(name);
        p.format = actions->format(name);
        p.path = actions->path(name);
        p.name = name;
        p.gui = actions->ui_state(name) != 0;
        p.has_window = actions->ui_geometry(name, p.win_x, p.win_y, p.win_w, p.win_h);
        p.layout = layout;
        if (!actions->save_state(name, tmp.string())) { err = "can't save the state"; return false; }

        Busy busy_guard(*this);
        std::vector<SessionLink> links;
        for (const SessionLink& l : collect_links())
            if (client_of(l.out) == name || client_of(l.in) == name) links.push_back(l);
        const PbView view = get_view ? get_view() : PbView();

        actions->close_host(name);
        for (int i = 0; i < 500 && !actions->uri(name).empty(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (!actions->uri(name).empty()) { err = "the plugin did not close"; return false; }

        std::string n = load_plugin(p);
        bool ok = !n.empty() && !actions->uri(n).empty();
        if (!ok) {                              // back to what worked
            p.layout = before;
            n = load_plugin(p);
            err = "can't load the plugin with " + layout;
            if (n.empty() || actions->uri(n).empty()) return false;
        }
        if (!actions->restore_state(n, tmp.string())) { err = "the state was not restored"; ok = false; }
        fs::remove_all(tmp, ec);

        IPatchbayModel* m = model ? model() : nullptr;
        if (m && m->is_open()) {
            std::set<std::string> ports;
            for (const auto& port : m->snapshot().ports) ports.insert(port.full);
            // in_L <-> in_1, in_R <-> in_2
            auto moved = [&](const std::string& full) {
                if (client_of(full) != name) return full;
                std::string port = full.substr(full.find(':'));
                if (ports.count(n + port)) return n + port;
                const std::string tail = port.size() > 2 ? port.substr(port.size() - 2) : "";
                const char* other = tail == "_L" ? "_1" : tail == "_R" ? "_2"
                                  : tail == "_1" ? "_L" : tail == "_2" ? "_R" : nullptr;
                if (other) port.replace(port.size() - 2, 2, other);
                return n + port;
            };
            for (const SessionLink& l : links) {
                const std::string out = moved(l.out), in = moved(l.in);
                if (ports.count(out) && ports.count(in)) m->connect(out, in);   // ports 3 and 4 may be gone
            }
        }
        if (set_view) {
            PbView v = view;
            auto it = v.nodes.find(name);
            if (it != v.nodes.end() && n != name) { v.nodes[n] = it->second; v.nodes.erase(name); }
            set_view(v);
        }
        return ok;
    }

private:
    std::string path_;

    struct Busy {
        SessionManager& s;
        explicit Busy(SessionManager& m) : s(m) { if (s.busy) s.busy(true); }
        ~Busy() { if (s.busy) s.busy(false); }
    };

    static std::string client_of(const std::string& full) {
        return full.substr(0, full.find(':'));
    }

    // map the client part of "client:port" to the new instance name.
    // false when it belongs to a plugin of the session that could not be loaded
    static bool translate(const std::string& full,
                          const std::map<std::string, std::string>& renamed,
                          const std::set<std::string>& saved_names, std::string& out) {
        size_t c = full.find(':');
        if (c == std::string::npos) return false;
        std::string client = full.substr(0, c);
        auto it = renamed.find(client);
        if (it != renamed.end()) { out = it->second + full.substr(c); return true; }
        if (saved_names.count(client)) return false;
        out = full;                                     // system or foreign client
        return true;
    }

    // The links to save. With the internal engine the whole graph, with JACK
    // the connections that touch one of our plugins.
    std::vector<SessionLink> collect_links() {
        std::vector<SessionLink> out;
        IPatchbayModel* m = model ? model() : nullptr;
        if (!m || !m->is_open()) return out;
        PbSnapshot s = m->snapshot();
        for (auto& l : s.links) {
            bool ours = engine == "internal" ||
                        s.luma_clients.count(client_of(l.out)) || s.luma_clients.count(client_of(l.in));
            if (ours) out.push_back({l.out, l.in});
        }
        return out;
    }

    static std::string unique_dir_name(const std::string& name, std::set<std::string>& used) {
        std::string base;
        for (unsigned char c : name)
            base += (std::isalnum(c) || c == '-' || c == '_' || c == '.') ? (char)c : '_';
        if (base.empty() || base[0] == '.') base = "plugin" + base;
        std::string out = base;
        for (int i = 2; !used.insert(out).second; ++i) out = base + "_" + std::to_string(i);
        return out;
    }
};
