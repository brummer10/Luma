/*
 * HostActions.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <cmath>

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cstdint>

/****************************************************************
    HostActions.hpp - let other parts of Luma (e.g. the patchbay)
        control a running LV2Host by the name of its engine instance
        (the JACK client name). One registry per application: the hosts
        of an application, and only those, are in its registry.

        The callbacks are invoked while the registry is locked,
        so remove() blocks until a running call has finished and
        a host can safely unregister itself before it goes away.
****************************************************************/

class HostActions {
public:
    // A control port (a knob) of a plugin
    struct CtrlInfo {
        uint32_t port = 0;
        std::string symbol, name, group;
        float min = 0.0f, max = 1.0f, def = 0.0f;
        bool stepped = false;       // a switch, an integer or a list
        uint32_t steps = 0;         // of a stepped one, 0: not known
        bool list = false;          // the steps are names
        bool log = false;           // logarithmic scale
        std::vector<float> points;  // the only values it takes (LV2 scale points)

        // the value of a position 0..1 of a control, and back
        float to_value(float n) const {
            n = n < 0.0f ? 0.0f : n > 1.0f ? 1.0f : n;
            if (points.size() > 1) return points[(size_t)std::lround(n * (points.size() - 1))];
            if (stepped && steps > 0) n = std::round(n * steps) / steps;
            const float v = log && min > 0.0f ? min * std::pow(max / min, n) : min + n * (max - min);
            return stepped && steps == 0 ? std::round(v) : v;
        }

        float to_norm(float v) const {
            float n = 0.0f;
            if (points.size() > 1) {
                size_t best = 0;
                for (size_t i = 1; i < points.size(); ++i)
                    if (std::fabs(points[i] - v) < std::fabs(points[best] - v)) best = i;
                n = (float)best / (points.size() - 1);
            } else if (log && min > 0.0f && v > 0.0f) {
                n = std::log(v / min) / std::log(max / min);
            } else if (max > min) {
                n = (v - min) / (max - min);
            }
            return n < 0.0f ? 0.0f : n > 1.0f ? 1.0f : n;
        }
    };
    struct PluginControls {
        std::string name, uri;
        std::vector<CtrlInfo> controls;
    };

    struct Entry {
        std::string layout;                  // channels "in/out" the instance runs with
        std::vector<std::string> layouts;    // the ones it accepts, empty: no choice
        std::function<void()> toggle_ui;   // show/hide the plugin GUI
        std::function<void(bool)> show_ui; // show (true) or hide the plugin GUI
        std::function<int()>  ui_state;    // -1 not supported, 0 hidden, 1 visible
        std::function<bool(int&, int&, int&, int&)> ui_geometry;   // x, y, w, h of the GUI window
        std::function<void()> close_host;  // end the plugin instance
        std::string uri;                   // plugin URI (LV2) or plugin id (CLAP)
        std::string format = "lv2";        // "lv2" or "clap", see PluginFormat
        std::string path;                  // CLAP: the .clap file
        std::function<bool(const std::string&)> save_state;     // state to a directory
        std::function<bool(const std::string&)> restore_state;  // state from a directory
        std::function<void(std::vector<CtrlInfo>&)> list_controls;  // the knobs of the plugin
        std::function<void(uint32_t, float)> set_control;           // port, value
        std::function<float(uint32_t)> get_control;
        bool state_unlocked = false;       // save/restore_state check themselves that the host lives
        unsigned seq = 0;                  // registration order
    };

    // The top level window the plugin GUIs stay above (the one the patchbay is
    // in), 0: none. Set once by the owner of the registry, asked when a GUI is
    // created or shown, as the patchbay window can move (plugin: the host).
    std::function<unsigned long()> owner_window;

    // A window of a plugin asks for another channel layout. Set by the application,
    // which has to reload the plugin later, not inside this call.
    std::function<void(const std::string&, const std::string&)> request_layout;
    unsigned long owner() { return owner_window ? owner_window() : 0; }

    // Hide the GUIs of all plugins (the patchbay goes away, the plugins keep
    // running) and remember which were visible, for restore_uis(). Hiding twice
    // keeps what was remembered. Returns the number of GUIs hidden now.
    int hide_uis() {
        std::lock_guard<std::mutex> l(mtx());
        int n = 0;
        for (auto& kv : entries()) {
            Entry& e = kv.second;
            if (e.show_ui && e.ui_state && e.ui_state() == 1) {
                e.show_ui(false);
                if (std::find(hidden_.begin(), hidden_.end(), kv.first) == hidden_.end())
                    hidden_.push_back(kv.first);
                ++n;
            }
        }
        return n;
    }

    // Show the GUIs again that hide_uis() has hidden (the patchbay is back).
    // Plugins that were closed meanwhile, or whose GUI is visible again, are skipped.
    int restore_uis() {
        std::lock_guard<std::mutex> l(mtx());
        int n = 0;
        for (auto& name : hidden_) {
            auto it = entries().find(name);
            if (it == entries().end()) continue;
            Entry& e = it->second;
            if (e.show_ui && e.ui_state && e.ui_state() == 0) { e.show_ui(true); ++n; }
        }
        hidden_.clear();
        return n;
    }

    // Called after a host was added or removed, by the thread that did it, no lock
    // is held. It has to be quick: let another thread do the work. Set it once,
    // before the first host is added.
    std::function<void()> on_change;

    void add(const std::string& name, Entry e) {
        {
            std::lock_guard<std::mutex> l(mtx());
            e.seq = ++counter();
            entries()[name] = std::move(e);
        }
        fire_change();
    }

    // The knobs of all plugins, in the order the plugins were registered
    std::vector<PluginControls> controls() {
        std::lock_guard<std::mutex> l(mtx());
        std::vector<std::pair<unsigned, std::string>> v;
        for (auto& kv : entries()) v.emplace_back(kv.second.seq, kv.first);
        std::sort(v.begin(), v.end());
        std::vector<PluginControls> out;
        for (auto& p : v) {
            Entry& e = entries()[p.second];
            if (!e.list_controls) continue;
            PluginControls pc;
            pc.name = p.second;
            pc.uri = e.uri;
            e.list_controls(pc.controls);
            out.push_back(std::move(pc));
        }
        return out;
    }

    bool set_control(const std::string& name, uint32_t port, float value) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        if (it == entries().end() || !it->second.set_control) return false;
        it->second.set_control(port, value);
        return true;
    }

    float get_control(const std::string& name, uint32_t port, float fallback = 0.0f) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        if (it == entries().end() || !it->second.get_control) return fallback;
        return it->second.get_control(port);
    }

    // names of the registered hosts, in the order they were registered
    std::vector<std::string> names() {
        std::lock_guard<std::mutex> l(mtx());
        std::vector<std::pair<unsigned, std::string>> v;
        for (auto& kv : entries()) v.emplace_back(kv.second.seq, kv.first);
        std::sort(v.begin(), v.end());
        std::vector<std::string> out;
        for (auto& p : v) out.push_back(p.second);
        return out;
    }

    std::string uri(const std::string& name) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        return it == entries().end() ? std::string() : it->second.uri;
    }

    std::string format(const std::string& name) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        return it == entries().end() ? std::string() : it->second.format;
    }

    std::string layout(const std::string& name) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        return it == entries().end() ? std::string() : it->second.layout;
    }

    std::vector<std::string> layouts(const std::string& name) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        return it == entries().end() ? std::vector<std::string>() : it->second.layouts;
    }

    std::string path(const std::string& name) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        return it == entries().end() ? std::string() : it->second.path;
    }

    // state_unlocked: called without the lock, it waits for the UI thread,
    // which may wait for the lock in remove()
    bool save_state(const std::string& name, const std::string& dir) {
        std::function<bool(const std::string&)> f;
        {
            std::lock_guard<std::mutex> l(mtx());
            auto it = entries().find(name);
            if (it == entries().end() || !it->second.save_state) return false;
            if (!it->second.state_unlocked) return it->second.save_state(dir);
            f = it->second.save_state;
        }
        return f && f(dir);
    }

    // state_unlocked: called without the lock, it waits for the UI thread,
    // which may wait for the lock in remove()
    bool restore_state(const std::string& name, const std::string& dir) {
        std::function<bool(const std::string&)> f;
        {
            std::lock_guard<std::mutex> l(mtx());
            auto it = entries().find(name);
            if (it == entries().end() || !it->second.restore_state) return false;
            if (!it->second.state_unlocked) return it->second.restore_state(dir);
            f = it->second.restore_state;
        }
        return f && f(dir);
    }

    // ask all hosts to end
    void close_all() {
        std::lock_guard<std::mutex> l(mtx());
        for (auto& kv : entries())
            if (kv.second.close_host) kv.second.close_host();
    }

    // wait until all hosts are gone, false on timeout
    bool wait_empty(int timeout_ms) {
        auto t0 = std::chrono::steady_clock::now();
        for (;;) {
            {
                std::lock_guard<std::mutex> l(mtx());
                if (entries().empty()) return true;
            }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(timeout_ms))
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    void remove(const std::string& name) {
        {
            std::lock_guard<std::mutex> l(mtx());
            entries().erase(name);
        }
        fire_change();
    }

    // returns false when no host is registered under that name
    bool toggle_ui(const std::string& name) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        if (it == entries().end() || !it->second.toggle_ui) return false;
        it->second.toggle_ui();
        return true;
    }

    // ask the host to shut down, it is closed by its UI loop
    bool close_host(const std::string& name) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        if (it == entries().end() || !it->second.close_host) return false;
        it->second.close_host();
        return true;
    }

    int ui_state(const std::string& name) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        if (it == entries().end() || !it->second.ui_state) return -1;
        return it->second.ui_state();
    }

    // position and size of the plugin window, false when not known
    bool ui_geometry(const std::string& name, int& x, int& y, int& w, int& h) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        if (it == entries().end() || !it->second.ui_geometry) return false;
        return it->second.ui_geometry(x, y, w, h);
    }

    // The registry of an application that has only one. Applications that can
    // run several times in a process (the plugin) have their own.
    static HostActions& global() {
        static HostActions g;
        return g;
    }

private:
    std::mutex mtx_;
    unsigned counter_ = 0;
    std::map<std::string, Entry> entries_;
    std::vector<std::string> hidden_;   // GUIs hide_uis() has hidden

    void fire_change() {
        if (on_change) on_change();
    }

    std::mutex& mtx() { return mtx_; }
    unsigned& counter() { return counter_; }
    std::map<std::string, Entry>& entries() { return entries_; }
};
