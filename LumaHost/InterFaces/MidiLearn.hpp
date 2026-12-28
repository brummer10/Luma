
/*
 * MidiLearn.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "HostActions.hpp"
#include "IDspEngine.hpp"

/****************************************************************
    MidiLearn.hpp - MIDI controllers to parameters of one plugin

        midi() runs in the audio thread and only notes what came
        in (atomics, no lock). poll() runs in the thread of the
        host and sets the parameters, so a controller acts with
        the rate of that loop, not sample accurate.
        Everything else may be called from any non realtime thread.
****************************************************************/

struct MidiMapping {
    int channel = -1;               // 0..15, -1: any
    int cc = -1;                    // 0..127
    float lo = 0.0f, hi = 1.0f;     // the range of the parameter (0..1), lo > hi: inverted
    int value = -1;                 // the last one received, -1: none yet
};

class MidiLearn {
public:
    // audio thread: true when the message is a controller which is mapped here
    bool midi(const uint8_t* d, uint32_t size) {
        if (size < 3 || (d[0] & 0xF0) != 0xB0) return false;
        const int k = (d[0] & 0x0F) * 128 + (d[1] & 0x7F);
        value_[k].store(SET | (d[2] & 0x7F), std::memory_order_relaxed);
        last_.store(k, std::memory_order_relaxed);
        pending_.store(true, std::memory_order_release);
        return mapped_[k].load(std::memory_order_relaxed);
    }

    // audio thread: a port which only brings controllers, may be null
    void read(IMidiPort* port, uint32_t nframes) {
        if (!port) return;
        IMidiBuffer* mb = port->midi_buffer(nframes);
        const uint32_t n = mb->event_count();
        for (uint32_t i = 0; i < n; ++i) {
            DspMidiEvent e;
            if (mb->get_event(i, e)) midi(e.data, e.size);
        }
    }

    void set_params(const std::vector<HostActions::CtrlInfo>& list) {
        std::lock_guard<std::mutex> l(m_);
        params_.clear();
        for (const auto& c : list) params_[c.port] = c;
    }

    // thread of the host: apply what came in, set(port, value)
    template <class F> void poll(F&& set) {
        if (!pending_.exchange(false, std::memory_order_acquire)) return;
        std::vector<std::pair<uint32_t, float>> out;
        {
            std::lock_guard<std::mutex> l(m_);
            if (learning_) {
                const int k = last_.exchange(-1);
                if (k >= 0) {
                    MidiMapping& m = map_[learn_port_];
                    m.channel = k / 128;
                    m.cc = k % 128;
                    learning_ = false;
                    update();
                }
            }
            for (int k = 0; k < KEYS; ++k) {
                const int v = value_[k].exchange(0, std::memory_order_relaxed);
                if (!v) continue;
                for (auto& e : map_) {
                    MidiMapping& m = e.second;
                    if (!matches(m, k)) continue;
                    m.value = v & 0x7F;
                    ++revision_;
                    auto p = params_.find(e.first);
                    if (p != params_.end()) out.push_back({e.first, scale(p->second, m)});
                }
            }
        }
        for (const auto& o : out) set(o.first, o.second);
    }

    // the next controller which comes in is the one of this parameter
    void learn(uint32_t port) {
        std::lock_guard<std::mutex> l(m_);
        learn_port_ = port;
        learning_ = true;
        last_.store(-1);
        ++revision_;
    }

    void cancel_learn() {
        std::lock_guard<std::mutex> l(m_);
        learning_ = false;
        ++revision_;
    }

    bool learning(uint32_t port) const {
        std::lock_guard<std::mutex> l(m_);
        return learning_ && learn_port_ == port;
    }

    bool get(uint32_t port, MidiMapping& out) const {
        std::lock_guard<std::mutex> l(m_);
        auto it = map_.find(port);
        if (it == map_.end()) return false;
        out = it->second;
        return true;
    }

    void set(uint32_t port, const MidiMapping& m) {
        std::lock_guard<std::mutex> l(m_);
        if (m.cc < 0 || m.cc > 127) return;
        map_[port] = m;
        update();
    }

    void remove(uint32_t port) {
        std::lock_guard<std::mutex> l(m_);
        map_.erase(port);
        update();
    }

    // changes with every mapping, learn or received value
    uint32_t revision() const { return revision_.load(); }

    // beside the state of the plugin in dir
    bool save(const std::string& dir) const {
        std::lock_guard<std::mutex> l(m_);
        const std::filesystem::path file = std::filesystem::path(dir) / "midimap";
        std::error_code ec;
        if (map_.empty()) { std::filesystem::remove(file, ec); return true; }
        std::ofstream f(file, std::ios::trunc);
        for (const auto& e : map_) {
            auto p = params_.find(e.first);
            f << e.first << ' ' << e.second.channel << ' ' << e.second.cc << ' '
              << e.second.lo << ' ' << e.second.hi << ' '
              << (p != params_.end() ? p->second.symbol : std::string()) << '\n';
        }
        return (bool)f;
    }

    void load(const std::string& dir) {
        std::lock_guard<std::mutex> l(m_);
        map_.clear();
        learning_ = false;
        std::ifstream f(std::filesystem::path(dir) / "midimap");
        std::string line;
        while (std::getline(f, line)) {
            std::istringstream in(line);
            uint32_t port;
            MidiMapping m;
            if (!(in >> port >> m.channel >> m.cc >> m.lo >> m.hi)) continue;
            if (m.cc < 0 || m.cc >= 128 || m.channel < -1 || m.channel >= 16) continue;
            std::string symbol;                 // names the parameter, the index may move
            std::getline(in >> std::ws, symbol);
            if (!symbol.empty())
                for (const auto& p : params_)
                    if (p.second.symbol == symbol) { port = p.first; break; }
            map_[port] = m;
        }
        update();
    }

private:
    static constexpr int KEYS = 16 * 128, SET = 0x100;

    static bool matches(const MidiMapping& m, int k) {
        return m.cc == k % 128 && (m.channel < 0 || m.channel == k / 128);
    }

    static float scale(const HostActions::CtrlInfo& c, const MidiMapping& m) {
        return c.to_value(m.lo + (m.hi - m.lo) * m.value / 127.0f);
    }

    // which controllers the audio thread keeps from the plugin, m_ is held
    void update() {
        for (int k = 0; k < KEYS; ++k) {
            bool used = false;
            for (const auto& e : map_) used = used || matches(e.second, k);
            mapped_[k].store(used, std::memory_order_relaxed);
        }
        ++revision_;
    }

    std::array<std::atomic<int>, KEYS> value_{};
    std::array<std::atomic<bool>, KEYS> mapped_{};
    std::atomic<int> last_{-1};
    std::atomic<bool> pending_{false};
    std::atomic<uint32_t> revision_{0};

    mutable std::mutex m_;                  // all below
    std::map<uint32_t, MidiMapping> map_;
    std::map<uint32_t, HostActions::CtrlInfo> params_;
    uint32_t learn_port_ = 0;
    bool learning_ = false;
};
