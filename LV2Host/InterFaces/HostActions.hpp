/*
 * HostActions.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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
    struct Entry {
        std::function<void()> toggle_ui;   // show/hide the plugin GUI
        std::function<int()>  ui_state;    // -1 not supported, 0 hidden, 1 visible
        std::function<bool(int&, int&, int&, int&)> ui_geometry;   // x, y, w, h of the GUI window
        std::function<void()> close_host;  // end the plugin instance
        std::string uri;                   // plugin URI
        std::function<bool(const std::string&)> save_state;     // state to a directory
        std::function<bool(const std::string&)> restore_state;  // state from a directory
        unsigned seq = 0;                  // registration order
    };

    void add(const std::string& name, Entry e) {
        std::lock_guard<std::mutex> l(mtx());
        e.seq = ++counter();
        entries()[name] = std::move(e);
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

    bool save_state(const std::string& name, const std::string& dir) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        return it != entries().end() && it->second.save_state && it->second.save_state(dir);
    }

    bool restore_state(const std::string& name, const std::string& dir) {
        std::lock_guard<std::mutex> l(mtx());
        auto it = entries().find(name);
        return it != entries().end() && it->second.restore_state && it->second.restore_state(dir);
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
        std::lock_guard<std::mutex> l(mtx());
        entries().erase(name);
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

    std::mutex& mtx() { return mtx_; }
    unsigned& counter() { return counter_; }
    std::map<std::string, Entry>& entries() { return entries_; }
};
