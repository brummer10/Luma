/*
 * InternalEngine.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <memory>
#include <stdexcept>
#include <string>

#include "IDspEngine.hpp"
#include "InternalGraph.hpp"

/****************************************************************
        Internal Implementation for IDspEngine
            engine backend for Luma LV2 host

        The engine of one plugin instance is a node of the
        InternalGraph. It has no driver of its own: the graph
        runs the node, in signal flow order, from the callback
        of the graph driver (for example one JACK client).
****************************************************************/

class InternalAudioPort final : public IAudioPort {
    std::shared_ptr<GraphPort> port;

public:
    explicit InternalAudioPort(std::shared_ptr<GraphPort> p) : port(std::move(p)) {}

    // bound by the graph before the node is run
    float* audio_buffer(uint32_t) override { return port->abuf; }
};

class InternalMidiPort final : public IMidiPort {
    std::shared_ptr<GraphPort> port;

public:
    explicit InternalMidiPort(std::shared_ptr<GraphPort> p) : port(std::move(p)) {}

    IMidiBuffer* midi_buffer(uint32_t) override { return port->mbuf; }
};

class InternalEngine final : public IDspEngine {
    std::shared_ptr<InternalGraph> graph;
    std::shared_ptr<GraphNode> node;
    ProcessCallback callback = nullptr;
    void* userdata = nullptr;

public:
    explicit InternalEngine(std::shared_ptr<InternalGraph> g) : graph(std::move(g)) {}

    ~InternalEngine() override { close(); }

    bool open(const std::string& name) override {
        if (node || !graph || !graph->running()) return false;
        node = graph->add_node(name);
        if (callback) graph->set_node_callback(node, callback, userdata);
        return true;
    }

    // realtime safe: the graph picks it up and compensates it
    void set_latency(uint32_t samples) override {
        if (node) node->latency.store(samples, std::memory_order_relaxed);
    }

    // from now on the graph runs the process callback
    bool activate() override {
        if (!node) return false;
        graph->set_active(node, true);
        return true;
    }

    void deactivate() override {
        if (node) graph->set_active(node, false);
    }

    void close() override {
        if (!node) return;
        graph->remove_node(node);   // the callback is not called after this
        node.reset();
    }

    // unique name inside the graph, used by the patchbay
    std::string instance_name() const override {
        return node ? node->name : std::string();
    }

    HostTransport transport() override { return graph ? graph->transport() : HostTransport{}; }
    uint32_t sample_rate() const override { return graph ? graph->sample_rate() : 0; }
    uint32_t buffer_size() const override { return graph ? graph->buffer_size() : 0; }

    void set_process_callback(ProcessCallback cb, void* ud) override {
        callback = cb;
        userdata = ud;
        if (node) graph->set_node_callback(node, cb, ud);
    }

    std::unique_ptr<IDspPort> create_audio_port(const std::string& name, bool input) override {
        if (!node) throw std::runtime_error("engine is not open");
        return std::make_unique<InternalAudioPort>(graph->add_port(node, name, input, false));
    }

    std::unique_ptr<IDspPort> create_midi_port(const std::string& name, bool input) override {
        if (!node) throw std::runtime_error("engine is not open");
        return std::make_unique<InternalMidiPort>(graph->add_port(node, name, input, true));
    }
};
