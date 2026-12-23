
/*
 * MultiHost.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */


#pragma once

#include "IPluginInstance.hpp"

#include <vector>
#include <memory>
#include <thread>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <mutex>

/****************************************************************
    MultiHost.hpp - run multiple plugin UI's in one UI thred
                    keep a vector with pointers to each instance
                    clean up all instances on exit
****************************************************************/

class MultiHost {
public:
    // T is the class of the plugin format, a Host without an argument
    template <class T = IPluginInstance>
    T* create_instance() {
        auto host = std::make_unique<T>();
        auto ptr = host.get();
        // add host to pending vector
        {
            std::lock_guard<std::mutex> l(queue_mtx);
            pending.push_back(std::move(host));
        }

        bool expected = false;
        if (ui_is_running.compare_exchange_strong(expected, true)) {
            run.store(true);
            ui_thread = std::thread(&MultiHost::run_ui, this);
        }
        return ptr;
    }

    // Run fn in the UI thread and wait for the result. For plugin formats that
    // need one "main thread" for all calls (CLAP). The caller is blocked while
    // fn runs, so fn may create widgets.
    bool invoke(std::function<bool()> fn) {
        if (!run.load() || std::this_thread::get_id() == ui_thread.get_id())
            return fn();
        std::packaged_task<bool()> task(std::move(fn));
        std::future<bool> done = task.get_future();
        {
            std::lock_guard<std::mutex> l(queue_mtx);
            tasks.push_back(std::move(task));
        }
        return done.get();
    }

    void run_ui() {
        while (run.load()) {
            // move new plugs to hosts vector, if needed
            std::vector<std::packaged_task<bool()>> todo;
            {
                std::lock_guard<std::mutex> l(queue_mtx);
                for (auto& h : pending)
                    hosts.push_back(std::move(h));
                pending.clear();
                todo.swap(tasks);
            }
            for (auto& t : todo) t();     // not under the lock

            for (auto it = hosts.begin(); it != hosts.end();) {
                auto& h = *it;
                h->runUi();
                if (h->isDown()) it = hosts.erase(it);
                else ++it;
            }
            if (!hosts.empty()) had_hosts = true;
            else if (had_hosts && on_empty) {
                had_hosts = false;
                auto cb = on_empty;
                cb();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    }

    // called from the UI thread when the last plugin was closed
    // (only after at least one plugin was running)
    std::function<void()> on_empty;

    void shutdown_all() {
        for (auto& h : hosts)
            h->request_shutdown();
        while(!hosts.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(32));
            #if defined(NOGUI)
            for (auto& h : hosts) {
                if (h && h->is_nogui() && !h->getRun()) h->closeHost();
            }
            #endif
        };
    }

    ~MultiHost() {
        shutdown_all();
        if (ui_is_running.exchange(false)) {
            run.store(false);
            if (ui_thread.joinable() && std::this_thread::get_id() != ui_thread.get_id()) {
                ui_thread.join();
            }
        }
        hosts.clear();
    }

private:
    std::vector<std::unique_ptr<IPluginInstance>> hosts;
    std::vector<std::unique_ptr<IPluginInstance>> pending;
    std::vector<std::packaged_task<bool()>> tasks;
    std::mutex queue_mtx;                   // pending and tasks
    std::thread ui_thread;
    std::atomic<bool> ui_is_running{false};
    std::atomic<bool> run{false};
    bool had_hosts = false;
};
