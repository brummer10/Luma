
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

#include <memory>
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

    static int jack_process(jack_nframes_t n, void* arg) {
        auto* self = static_cast<JackEngine*>(arg);
        if (self->callback) self->callback(n, self->userdata);
        return 0;
    }

public:
    ~JackEngine() override {
        close();
    }

    bool open(const std::string& name) override {
        if (client) return false;
        client = jack_client_open(name.c_str(), JackNullOption, nullptr);
        if (!client) return false;
        jack_set_process_callback(client, jack_process, this);
        client_name = jack_get_client_name(client);
        JackClientRegistry::add(client_name);
        return true;
    }

    bool activate() override {
        return client && jack_activate(client) == 0;
    }

    void deactivate() override {
        if (client) jack_deactivate(client);
    }

    void close() override {
        if (!client) return;

        deactivate();
        JackClientRegistry::remove(client_name);
        client_name.clear();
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

    void set_process_callback(ProcessCallback cb, void* userdata) override {
        callback = cb;
        this->userdata = userdata;
    }

    std::unique_ptr<IDspPort> create_audio_port(
            const std::string& name, bool input) override {

        auto flags = input ? JackPortIsInput : JackPortIsOutput;
        jack_port_t* p = jack_port_register(client, name.c_str(),
                                JACK_DEFAULT_AUDIO_TYPE, flags, 0);

        if (!p)
            throw std::runtime_error("audio port register failed");

        return std::make_unique<JackAudioPort>(p);
    }

    std::unique_ptr<IDspPort> create_midi_port(
            const std::string& name, bool input) override {

        auto flags = input ? JackPortIsInput : JackPortIsOutput;
        jack_port_t* p = jack_port_register(client, name.c_str(),
                                JACK_DEFAULT_MIDI_TYPE, flags, 0);

        if (!p)
            throw std::runtime_error("midi port register failed");

        return std::make_unique<JackMidiPort>(p);
    }
};
