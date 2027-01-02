
/*
 * JackEngine.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */


#pragma once

#include <jack/jack.h>
#include <jack/midiport.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <functional>
#include <string>
#include <vector>
#include <stdexcept>
#include <cstring>
#include <mutex>
#include <set>

#include "IDspEngine.hpp"

/****************************************************************
        JACK Implementation for IDspEngine
            engine backend for Luma LV2 host
****************************************************************/

/****************************************************************
        JackClientRegistry - names of all JACK clients created by
            Luma in this process. Thread safe, so the patchbay can
            tell Luma's own clients from foreign ones.
****************************************************************/

class JackClientRegistry {
public:
    static void add(const std::string& n) {
        std::lock_guard<std::mutex> l(mtx());
        names().insert(n);
    }
    static void remove(const std::string& n) {
        std::lock_guard<std::mutex> l(mtx());
        names().erase(n);
    }
    static std::set<std::string> list() {
        std::lock_guard<std::mutex> l(mtx());
        return names();
    }
private:
    static std::mutex& mtx() { static std::mutex m; return m; }
    static std::set<std::string>& names() { static std::set<std::string> s; return s; }
};

class JackMidiBuffer final : public IMidiBuffer {
    void* buf = nullptr;

public:
    void set_buffer(void* b) { buf = b; }

    void clear() override {
        jack_midi_clear_buffer(buf);
    }

    uint32_t event_count() const override {
        return jack_midi_get_event_count(buf);
    }

    bool get_event(uint32_t index, DspMidiEvent& ev) override {
        jack_midi_event_t j;
        if (jack_midi_event_get(&j, buf, index))
            return false;

        ev.frame = j.time;
        ev.data  = j.buffer;
        ev.size  = j.size;
        return true;
    }

    bool write_event(uint32_t frame, const uint8_t* data, uint32_t size) override {
        return jack_midi_event_write(buf, frame, data, size) == 0;
    }
};

class JackAudioPort final : public IAudioPort {
    jack_port_t* port = nullptr;

public:
    explicit JackAudioPort(jack_port_t* p) : port(p) {}

    float* audio_buffer(uint32_t nframes) override {
        return static_cast<float*>(jack_port_get_buffer(port, nframes));
    }
};

class JackMidiPort final : public IMidiPort {
    jack_port_t* port = nullptr;
    JackMidiBuffer midi;

public:
    explicit JackMidiPort(jack_port_t* p) : port(p) {}

    IMidiBuffer* midi_buffer(uint32_t nframes) override {
        midi.set_buffer(jack_port_get_buffer(port, nframes));
        return &midi;
    }
};

class JackEngine final : public IDspEngine {
    jack_client_t* client = nullptr;
    std::string client_name;
    ProcessCallback callback = nullptr;
    void* userdata = nullptr;
    bool active = false;
    std::atomic<bool> server_down{false};   // the server is gone, see shutdown_cb()
    // the ports of this client, they are unregistered before the client is closed
    std::mutex ports_mtx;
    std::vector<jack_port_t*> ports;

    // The server went away. We must not call JACK from here, close() knows.
    static void shutdown_cb(void* arg) {
        auto* self = static_cast<JackEngine*>(arg);
        self->server_down.store(true);
        std::fprintf(stderr, "Luma: the JACK server is gone\n");
        auto cb = on_server_shutdown;
        if (cb) cb();
    }

    static int jack_process(jack_nframes_t n, void* arg) {
        auto* self = static_cast<JackEngine*>(arg);
        if (self->callback) self->callback(n, self->userdata);
        return 0;
    }

public:
    // Called when the JACK server goes away (it quits, or kicks the client out), from a
    // JACK thread, not a realtime one. Set it once, before an engine is opened. Only
    // the program knows what to do: it should end, Luma sends itself SIGTERM.
    static inline std::function<void()> on_server_shutdown;

    ~JackEngine() override {
        close();
    }

    bool open(const std::string& name) override {
        if (client) return false;
        client = jack_client_open(name.c_str(), JackNullOption, nullptr);
        if (!client) return false;
        jack_set_process_callback(client, jack_process, this);
        jack_on_shutdown(client, shutdown_cb, this);
        client_name = jack_get_client_name(client);
        JackClientRegistry::add(client_name);
        return true;
    }

    bool activate() override {
        if (!client) return false;
        if (active) return true;
        active = jack_activate(client) == 0;
        return active;
    }

    // once is enough, the graph and close() both ask for it
    void deactivate() override {
        if (client && active && !server_down.load()) jack_deactivate(client);
        active = false;
    }

    void close() override {
        if (!client) return;

        deactivate();                       // no realtime thread after this
        JackClientRegistry::remove(client_name);
        client_name.clear();
        if (!server_down.load()) {      // nobody to talk to when the server is gone
            // Unregister the ports ourselves, before the client goes. The libjack of
            // PipeWire frees the buffers of the ports in jack_client_close()
            std::lock_guard<std::mutex> l(ports_mtx);
            for (jack_port_t* p : ports) jack_port_unregister(client, p);
            ports.clear();
        }
        jack_client_close(client);
        client = nullptr;
    }

    std::string instance_name() const override { return client_name; }

    // Connect the audio ports of this client to the physical ports, in
    // order (in_1 <- first capture port, out_1 -> first playback port ...).
    void autoconnect_physical() {
        if (!client) return;
        const std::string prefix = client_name + ":";
        auto list = [&](unsigned long flags, bool ours) {
            std::vector<std::string> v;
            const char** p = jack_get_ports(client, nullptr, JACK_DEFAULT_AUDIO_TYPE, flags);
            if (!p) return v;
            for (const char** q = p; *q; ++q)
                if ((std::strncmp(*q, prefix.c_str(), prefix.size()) == 0) == ours)
                    v.push_back(*q);
            jack_free(p);
            return v;
        };
        auto cap = list(JackPortIsPhysical | JackPortIsOutput, false);
        auto in  = list(JackPortIsInput, true);
        for (size_t i = 0; i < cap.size() && i < in.size(); ++i)
            jack_connect(client, cap[i].c_str(), in[i].c_str());
        auto play = list(JackPortIsPhysical | JackPortIsInput, false);
        auto out  = list(JackPortIsOutput, true);
        for (size_t i = 0; i < play.size() && i < out.size(); ++i)
            jack_connect(client, out[i].c_str(), play[i].c_str());
    }

    uint32_t sample_rate() const override {
        return client ? jack_get_sample_rate(client) : 0;
    }

    uint32_t buffer_size() const override {
        return client ? jack_get_buffer_size(client) : 0;
    }

    // The JACK transport. Tempo, time signature and bar position need a timebase
    // master, without one the position follows the frame at the default tempo.
    HostTransport transport() override {
        HostTransport t;
        if (!client || server_down.load()) return t;
        jack_position_t pos;
        t.playing = jack_transport_query(client, &pos) == JackTransportRolling;
        t.has_position = true;
        t.frame = pos.frame;
        const double sr = jack_get_sample_rate(client);
        if ((pos.valid & JackPositionBBT) && pos.beats_per_minute > 0.0 &&
                pos.beats_per_bar > 0.0f && pos.beat_type > 0.0f && pos.ticks_per_beat > 0.0) {
            t.tempo = pos.beats_per_minute;
            t.numerator = static_cast<int>(pos.beats_per_bar);
            t.denominator = static_cast<int>(pos.beat_type);
            const double beats = (pos.bar - 1) * static_cast<double>(pos.beats_per_bar) +
                                 (pos.beat - 1) + pos.tick / pos.ticks_per_beat;
            t.position = beats * 4.0 / pos.beat_type;
        } else if (sr > 0.0) {
            t.position = pos.frame / sr * t.tempo / 60.0;
        }
        return t;
    }

    void set_process_callback(ProcessCallback cb, void* userdata) override {
        callback = cb;
        this->userdata = userdata;
    }

    void keep_port(jack_port_t* p) {
        std::lock_guard<std::mutex> l(ports_mtx);
        ports.push_back(p);
    }

    std::unique_ptr<IDspPort> create_audio_port(
            const std::string& name, bool input) override {

        auto flags = input ? JackPortIsInput : JackPortIsOutput;
        jack_port_t* p = jack_port_register(client, name.c_str(),
                                JACK_DEFAULT_AUDIO_TYPE, flags, 0);

        if (!p)
            throw std::runtime_error("audio port register failed");
        keep_port(p);

        return std::make_unique<JackAudioPort>(p);
    }

    std::unique_ptr<IDspPort> create_midi_port(
            const std::string& name, bool input) override {

        auto flags = input ? JackPortIsInput : JackPortIsOutput;
        jack_port_t* p = jack_port_register(client, name.c_str(),
                                JACK_DEFAULT_MIDI_TYPE, flags, 0);

        if (!p)
            throw std::runtime_error("midi port register failed");
        keep_port(p);

        return std::make_unique<JackMidiPort>(p);
    }
};
