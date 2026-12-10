/*
 * ParamSlots.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "HostActions.hpp"
#include "Parameter.h"          // THAP: Params

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

/****************************************************************
    ParamSlots.h - the knobs of the plugins in the rack as parameters
        for the host of the Luma plugin (VST3 / CLAP)

    The host reads the list of parameters once, so there is a fixed
    pool of them. All of them are hidden and called "-" until a plugin
    is loaded: its knobs (control ports) get the next free slots, in
    the order of the plugins. A slot is free again when the plugin
    goes. The host is told every time (Params / notify).

    A slot should stay the same knob when a project is loaded again,
    the automation of the host depends on it. The table of the slots
    goes with the state (save() / load()). The plugins of a session are
    loaded in the order they were saved, so a plugin is found again by its
    URI and its number among the plugins of this URI.

    The host sets a parameter in the audio thread: it is remembered
    there (a bit and a value), a thread of ours gives it to the plugin.
    The same thread looks at the knobs about every 20 ms: what is turned in
    the GUI of a plugin, or by a preset, goes to the host.
****************************************************************/

class ParamSlots {
public:
    static constexpr int POOL = 64;         // one bit of dirty_ for each
    static constexpr const char* FILENAME = "luma-slots.txt";

    struct Slot {
        bool used = false;
        std::string inst, uri, symbol;      // the plugin instance and its knob
        uint32_t port = 0;
        float min = 0.0f, max = 1.0f;
        bool stepped = false;
    };

    // notify: tells the host that the parameters changed (called without a lock).
    // The registry has to outlive this object.
    ParamSlots(Params& params, HostActions& actions, std::function<void()> notify,
               bool start_thread = true)
        : params_(params), actions_(actions), notify_(std::move(notify)),
          sync_(std::make_shared<Sync>()) {
        for (int i = 0; i < POOL; ++i) {
            params_.registerParam("-", "", 0.0, 1.0, 0.0, 0.0, &pool_[i], false, Is_FLOAT);
            params_.setParamHidden(i, true);
        }
        actions_.on_change = [s = sync_]() { s->rebuild.store(true); s->cv.notify_one(); };
        if (start_thread) {
            sync_->run.store(true);
            thread_ = std::thread([this, s = sync_]() { loop(s); });
        }
    }

    ~ParamSlots() { stop(); }

    ParamSlots(const ParamSlots&) = delete;
    ParamSlots& operator=(const ParamSlots&) = delete;

    void stop() {
        sync_->run.store(false);
        sync_->cv.notify_one();
        if (thread_.joinable()) thread_.join();
    }

    // the host set a parameter. Audio thread: nothing but atomics.
    void parameter_changed(int id, double value) {
        if (id < 0 || id >= POOL) return;
        pending_[id].store(static_cast<float>(value), std::memory_order_relaxed);
        dirty_.fetch_or(uint64_t(1) << id, std::memory_order_release);
    }

    // give what the host has set to the plugins (our thread, or a test)
    void apply_dirty() {
        uint64_t m = dirty_.exchange(0, std::memory_order_acquire);
        while (m) {
            const int i = __builtin_ctzll(m);
            m &= m - 1;
            Slot s;
            float v = pending_[i].load(std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> l(mtx_);
                s = slots_[i];
                if (!s.used) continue;
                if (s.stepped) v = std::round(v);
                v = std::min<float>(std::max<float>(v, s.min), s.max);
                seen_[i] = v;       // set by us, poll_controls() must not send it back
            }
            actions_.set_control(s.inst, s.port, v);
        }
    }

    // A knob was turned in the GUI of a plugin, a preset was loaded: tell the host.
    // The value of the plugin is compared with the last one we saw or set, so what the
    // host set itself does not come back. THAP sends it to the host with the next
    // block (Params: dirty and controllerChanged).
    void poll_controls() {
        for (int i = 0; i < POOL; ++i) {
            Slot s;
            {
                std::lock_guard<std::mutex> l(mtx_);
                if (!slots_[i].used) continue;
                s = slots_[i];
            }
            const float v = actions_.get_control(s.inst, s.port, std::nanf(""));
            if (std::isnan(v)) continue;
            {
                std::lock_guard<std::mutex> l(mtx_);
                if (!slots_[i].used || slots_[i].inst != s.inst || slots_[i].port != s.port) continue;
                if (v == seen_[i]) continue;
                seen_[i] = v;
            }
            float value = v;
            if (s.stepped) value = std::round(value);
            value = std::min<float>(std::max<float>(value, s.min), s.max);
            if (std::fabs(value - pool_[i]) <= (s.max - s.min) * 1e-6f) continue;
            pool_[i] = value;
            params_.setParamDirty(i, true);
            params_.controllerChanged.store(true, std::memory_order_release);
        }
    }

    // match the slots with the plugins that are there now
    void rebuild() {
        struct Cand { std::string inst, uri; int occ; HostActions::CtrlInfo c; };
        std::vector<Cand> cands;
        std::map<std::string, int> occ;
        for (auto& pl : actions_.controls()) {
            const int o = occ[pl.uri]++;
            for (auto& c : pl.controls) cands.push_back({pl.name, pl.uri, o, c});
        }

        bool changed = false;
        {
            std::lock_guard<std::mutex> l(mtx_);
            // knobs that are gone
            for (int i = 0; i < POOL; ++i) {
                if (!slots_[i].used) continue;
                bool there = false;
                for (auto& k : cands)
                    if (k.inst == slots_[i].inst && k.c.symbol == slots_[i].symbol) { there = true; break; }
                if (!there) { release(i); changed = true; }
            }
            // new knobs: the slot of the last time, or the first free one
            for (auto& k : cands) {
                bool has = false;
                for (auto& s : slots_)
                    if (s.used && s.inst == k.inst && s.symbol == k.c.symbol) { has = true; break; }
                if (has) continue;
                int idx = -1;
                auto it = saved_.find(std::make_tuple(k.uri, k.occ, k.c.symbol));
                if (it != saved_.end() && !slots_[it->second].used) idx = it->second;
                for (int i = 0; idx < 0 && i < POOL; ++i)
                    if (!slots_[i].used) idx = i;
                if (idx < 0) break;                     // the pool is full
                assign(idx, k.inst, k.uri, k.c);
                changed = true;
            }
        }
        if (changed && notify_) notify_();
    }

    // the table of the slots, into a directory of the state
    bool save(const std::filesystem::path& dir) {
        std::map<std::string, int> occ_of;
        {
            std::map<std::string, int> cnt;
            for (auto& n : actions_.names()) occ_of[n] = cnt[actions_.uri(n)]++;
        }
        std::ofstream f(dir / FILENAME, std::ios::trunc);
        if (!f) return false;
        std::lock_guard<std::mutex> l(mtx_);
        for (int i = 0; i < POOL; ++i) {
            const Slot& s = slots_[i];
            if (!s.used) continue;
            auto it = occ_of.find(s.inst);
            if (it == occ_of.end()) continue;
            f << i << '\t' << s.uri << '\t' << it->second << '\t' << s.symbol << '\n';
        }
        return bool(f);
    }

    // the table of a state, before its plugins are loaded
    void load(const std::filesystem::path& dir) {
        std::map<std::tuple<std::string, int, std::string>, int> m;
        std::ifstream f(dir / FILENAME);
        std::string line;
        while (std::getline(f, line)) {
            std::istringstream is(line);
            std::string si, uri, so, sym;
            if (!std::getline(is, si, '\t') || !std::getline(is, uri, '\t') ||
                !std::getline(is, so, '\t') || !std::getline(is, sym)) continue;
            int i = -1, o = -1;
            try { i = std::stoi(si); o = std::stoi(so); } catch (...) { continue; }
            if (i < 0 || i >= POOL || o < 0) continue;
            m[std::make_tuple(uri, o, sym)] = i;
        }
        std::lock_guard<std::mutex> l(mtx_);
        saved_ = std::move(m);
    }

    // for tests
    Slot slot(int i) {
        std::lock_guard<std::mutex> l(mtx_);
        return slots_[i];
    }
    float value(int i) const { return pool_[i]; }

private:
    struct Sync {
        std::mutex m;
        std::condition_variable cv;
        std::atomic<bool> rebuild{false};
        std::atomic<bool> run{false};
    };

    void loop(std::shared_ptr<Sync> s) {
        unsigned tick = 0;
        std::unique_lock<std::mutex> l(s->m);
        while (s->run.load()) {
            s->cv.wait_for(l, std::chrono::milliseconds(5));
            if (!s->run.load()) break;
            l.unlock();
            if (s->rebuild.exchange(false)) rebuild();
            apply_dirty();
            if (++tick % 4 == 0) poll_controls();       // about every 20 ms
            l.lock();
        }
    }

    // mtx_ is held
    void assign(int idx, const std::string& inst, const std::string& uri,
                const HostActions::CtrlInfo& c) {
        Slot& s = slots_[idx];
        s.used = true;
        s.inst = inst;
        s.uri = uri;
        s.symbol = c.symbol;
        s.port = c.port;
        s.min = c.min;
        s.max = c.max;
        s.stepped = c.stepped;
        // VST3 has no groups here (one unit): the plugin is part of the name
        params_.setParamInfo(idx, inst + ": " + c.name, inst, c.min, c.max, c.def,
                             c.stepped ? 1.0 : 0.0, c.stepped);
        params_.setParamHidden(idx, false);
        pool_[idx] = actions_.get_control(inst, c.port, c.def);
        seen_[idx] = pool_[idx];
    }

    void release(int idx) {
        slots_[idx] = Slot();
        params_.setParamInfo(idx, "-", "", 0.0, 1.0, 0.0, 0.0, false);
        params_.setParamHidden(idx, true);
        pool_[idx] = 0.0f;
        seen_[idx] = 0.0f;
    }

    Params& params_;
    HostActions& actions_;
    std::function<void()> notify_;
    std::shared_ptr<Sync> sync_;
    std::thread thread_;

    std::mutex mtx_;                                // slots_ and saved_
    std::array<Slot, POOL> slots_;
    std::map<std::tuple<std::string, int, std::string>, int> saved_;   // uri, number, symbol -> slot
    float pool_[POOL] = {};                         // the values the host sees
    std::array<float, POOL> seen_{};                // the last value of each knob we saw or set (mtx_)
    std::array<std::atomic<float>, POOL> pending_{};
    std::atomic<uint64_t> dirty_{0};
};
