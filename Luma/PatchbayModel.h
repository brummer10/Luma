/*
 * PatchbayModel.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

/****************************************************************
    PatchbayModel.h - what the patchbay window needs to know about
    a graph. Implemented by JackPatchbay (the JACK graph) and by
    InternalPatchbay (the graph of the internal engine).
****************************************************************/

struct PbPort {
    std::string full;       // "client:port"
    std::string client;
    std::string name;
    bool is_input = false;
    bool is_midi  = false;
    bool physical = false;
};

struct PbLink {
    std::string out;        // full name of the output port
    std::string in;         // full name of the input port
    bool midi = false;
};

struct PbSnapshot {
    std::vector<PbPort> ports;
    std::vector<PbLink> links;
    std::set<std::string> luma_clients;        // the clients that are Luma plugins
    std::map<std::string, uint32_t> latency;   // samples, per plugin (the internal engine)
    uint32_t sample_rate = 0;
    uint32_t buffer_size = 0;   // frames per cycle of the engine, as it is now
    uint32_t block_limit = 0;   // the block size the plugins were told, 0: not known
};

// What the patchbay window remembers about its own view, saved in a session
struct PbView {
    bool open = false;          // the window was shown
    bool show_all = false;      // all JACK clients, not only Luma
    bool auto_fit = true;       // the graph is fitted into the window
    bool dock = true;           // the plugin dock at the bottom of the window is shown
    double zoom = 1.0;
    double x = 0, y = 0;        // pan offset
    std::map<std::string, std::pair<double, double>> nodes;   // nodes placed by hand
};

class IPatchbayModel {
public:
    virtual ~IPatchbayModel() = default;

    // Called when the graph changed. May be called from any thread, so it
    // must be thread safe and must not call back into the model. Set it
    // before open().
    virtual void set_on_change(std::function<void()> cb) = 0;

    virtual bool open() = 0;
    virtual void close() = 0;               // no callback after this returns
    virtual bool is_open() const = 0;

    virtual PbSnapshot snapshot() = 0;
    // true when snapshot() changed without a call of the on_change callback
    virtual bool needs_refresh() { return false; }
    virtual bool connect(const std::string& out, const std::string& in) = 0;
    virtual bool disconnect(const std::string& out, const std::string& in) = 0;
};
