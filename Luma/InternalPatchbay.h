/*
 * InternalPatchbay.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>

#include "InternalGraph.hpp"
#include "PatchbayModel.h"

/****************************************************************
    InternalPatchbay.h - patchbay model for the InternalGraph.

    The nodes are the plugin instances, the "system" node holds the
    ports of the driver (capture_N / playback_N, midi_capture_1 /
    midi_playback_1) and is shown like the JACK system client.
****************************************************************/

class InternalPatchbay final : public IPatchbayModel {
public:
    explicit InternalPatchbay(std::shared_ptr<InternalGraph> g)
        : graph(std::move(g)), state(std::make_shared<State>()) {
        // the state outlives the model, a late call from the graph is harmless
        auto st = state;
        graph->on_change = [st]() {
            std::function<void()> f;
            {
                std::lock_guard<std::mutex> l(st->m);
                f = st->cb;
            }
            if (f) f();
        };
    }

    ~InternalPatchbay() override { close(); }

    void set_on_change(std::function<void()> cb) override {
        std::lock_guard<std::mutex> l(state->m);
        state->cb = std::move(cb);
    }

    bool open() override { return graph->running(); }

    void close() override {
        std::lock_guard<std::mutex> l(state->m);
        state->cb = nullptr;
    }

    bool is_open() const override { return graph->running(); }

    PbSnapshot snapshot() override {
        PbSnapshot s;
        InternalGraph::Snapshot g = graph->snapshot();
        s.latency = g.latency;
        s.sample_rate = g.sample_rate;
        s.buffer_size = g.buffer_size;
        s.block_limit = g.block_limit;
        shown_in  = graph->shown_inputs();
        shown_out = graph->shown_outputs();
        for (auto& p : g.ports) {
            if (p.node == InternalGraph::SYSTEM && hidden(p.name)) continue;
            PbPort pp;
            pp.client   = p.node;
            pp.name     = p.name;
            pp.full     = p.node + ":" + p.name;
            pp.is_input = p.input;
            pp.is_midi  = p.midi;
            pp.physical = p.node == InternalGraph::SYSTEM;
            if (!pp.physical) s.luma_clients.insert(p.node);
            s.ports.push_back(pp);
        }
        for (auto& l : g.links) {
            if (hidden_full(l.out) || hidden_full(l.in)) continue;
            PbLink pl;
            pl.out  = l.out;
            pl.in   = l.in;
            pl.midi = l.midi;
            s.links.push_back(pl);
        }
        return s;
    }

    bool needs_refresh() override {
        return shown_in != graph->shown_inputs() || shown_out != graph->shown_outputs();
    }

    bool connect(const std::string& out, const std::string& in) override {
        return graph->connect(out, in);
    }

    bool disconnect(const std::string& out, const std::string& in) override {
        return graph->disconnect(out, in);
    }

private:
    // a system audio port beyond the channels in use: capture_N is an input of
    // the driver, playback_N an output
    bool hidden(const std::string& port) const {
        auto beyond = [&port](const char* prefix, int shown) {
            const std::string p = prefix;
            return shown > 0 && port.compare(0, p.size(), p) == 0 && std::atoi(port.c_str() + p.size()) > shown;
        };
        return beyond("capture_", shown_in) || beyond("playback_", shown_out);
    }

    bool hidden_full(const std::string& full) const {
        const std::string system = std::string(InternalGraph::SYSTEM) + ":";
        return full.compare(0, system.size(), system) == 0 && hidden(full.substr(system.size()));
    }

    std::atomic<int> shown_in{0}, shown_out{0};    // as of the last snapshot()

    struct State {
        std::mutex m;
        std::function<void()> cb;
    };

    std::shared_ptr<InternalGraph> graph;
    std::shared_ptr<State> state;
};
