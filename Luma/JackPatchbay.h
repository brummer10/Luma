
/*
 * JackPatchbay.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <jack/jack.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "JackEngine.hpp"   // JackClientRegistry
#include "PatchbayModel.h"

/****************************************************************
    JackPatchbay.h - model/controller for the Luma patchbay

    Uses its own (port-less) JACK client to
      - list ports and connections
      - connect / disconnect ports
      - get notified when the JACK graph changes

    The JACK notification callbacks run in a JACK thread. They only
    set a flag and call on_change(), they never call back into JACK.
****************************************************************/

class JackPatchbay : public IPatchbayModel {
public:
    // called from a JACK thread when the graph changed. Must be thread safe.
    std::function<void()> on_change;                // use set_on_change()
    std::mutex cbm;                                 // protects on_change

    ~JackPatchbay() override { close(); }

    void set_on_change(std::function<void()> cb) override {
        std::lock_guard<std::mutex> l(cbm);
        on_change = std::move(cb);
    }

    bool open() override { return open_client("luma-patchbay"); }

    bool open_client(const char* name) {
        if (client) return true;
        jack_status_t st;
        client = jack_client_open(name, JackNoStartServer, &st);
        if (!client) return false;

        own_name = jack_get_client_name(client);
        alive.store(true);

        jack_set_process_callback(client, [](jack_nframes_t, void*) -> int { return 0; }, nullptr);
        jack_set_port_registration_callback(client, port_registration_cb, this);
        jack_set_port_connect_callback(client, port_connect_cb, this);
        jack_set_client_registration_callback(client, client_registration_cb, this);
        jack_set_buffer_size_callback(client, buffer_size_cb, this);
        jack_set_sample_rate_callback(client, sample_rate_cb, this);
        jack_on_shutdown(client, shutdown_cb, this);

        if (jack_activate(client) != 0) {
            jack_client_close(client);
            client = nullptr;
            alive.store(false);
            return false;
        }
        return true;
    }

    void close() override {
        if (client) {
            // after a server shutdown the client handle is still ours to close.
            // When this returns no callback is running any more.
            jack_client_close(client);
            client = nullptr;
            alive.store(false);
        }
        std::lock_guard<std::mutex> l(cbm);
        on_change = nullptr;
    }

    bool is_open() const override { return client && alive.load(); }

    PbSnapshot snapshot() override {
        PbSnapshot s;
        if (!is_open()) return s;
        s.sample_rate = jack_get_sample_rate(client);
        s.buffer_size = jack_get_buffer_size(client);
        s.luma_clients = JackClientRegistry::list();

        const char** names = jack_get_ports(client, nullptr, nullptr, 0);
        if (!names) return s;

        for (const char** n = names; *n; ++n) {
            jack_port_t* p = jack_port_by_name(client, *n);
            if (!p) continue;

            const char* type = jack_port_type(p);
            bool is_midi  = type && std::strcmp(type, JACK_DEFAULT_MIDI_TYPE)  == 0;
            bool is_audio = type && std::strcmp(type, JACK_DEFAULT_AUDIO_TYPE) == 0;
            if (!is_midi && !is_audio) continue;

            std::string full = *n;
            size_t c = full.find(':');
            if (c == std::string::npos) continue;

            PbPort pp;
            pp.full     = full;
            pp.client   = full.substr(0, c);
            pp.name     = full.substr(c + 1);
            int flags   = jack_port_flags(p);
            pp.is_input = flags & JackPortIsInput;
            pp.physical = flags & JackPortIsPhysical;
            pp.is_midi  = is_midi;
            if (pp.client == own_name) continue;
            s.ports.push_back(pp);
        }

        for (auto& pp : s.ports) {
            if (pp.is_input) continue;
            jack_port_t* p = jack_port_by_name(client, pp.full.c_str());
            if (!p) continue;
            const char** conns = jack_port_get_all_connections(client, p);
            if (!conns) continue;
            for (const char** c = conns; *c; ++c) {
                PbLink l;
                l.out  = pp.full;
                l.in   = *c;
                l.midi = pp.is_midi;
                s.links.push_back(l);
            }
            jack_free(conns);
        }
        jack_free(names);
        return s;
    }

    bool connect(const std::string& out, const std::string& in) override {
        if (!is_open()) return false;
        int r = jack_connect(client, out.c_str(), in.c_str());
        return r == 0 || r == EEXIST;
    }

    bool disconnect(const std::string& out, const std::string& in) override {
        if (!is_open()) return false;
        return jack_disconnect(client, out.c_str(), in.c_str()) == 0;
    }

private:
    jack_client_t* client = nullptr;
    std::string own_name;
    std::atomic<bool> alive{false};

    void notify() {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> l(cbm);
            cb = on_change;     // copy, close() may clear it
        }
        if (cb) cb();
    }

    static void port_registration_cb(jack_port_id_t, int, void* a) {
        static_cast<JackPatchbay*>(a)->notify();
    }
    static void port_connect_cb(jack_port_id_t, jack_port_id_t, int, void* a) {
        static_cast<JackPatchbay*>(a)->notify();
    }
    static void client_registration_cb(const char*, int, void* a) {
        static_cast<JackPatchbay*>(a)->notify();
    }
    // the window shows them, 0: accept the change
    static int buffer_size_cb(jack_nframes_t, void* a) {
        static_cast<JackPatchbay*>(a)->notify();
        return 0;
    }
    static int sample_rate_cb(jack_nframes_t, void* a) {
        static_cast<JackPatchbay*>(a)->notify();
        return 0;
    }
    static void shutdown_cb(void* a) {
        auto* self = static_cast<JackPatchbay*>(a);
        self->alive.store(false);
        self->notify();
    }
};
