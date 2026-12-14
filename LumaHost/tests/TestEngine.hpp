/*
 * TestEngine.hpp - an engine the test drives by hand: ports with buffers the test
 * can read and write, process() is called by run().
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#pragma once

#include <map>
#include <string>
#include <vector>

#include "IDspEngine.hpp"

struct TestAudioPort : IAudioPort {
    std::vector<float> buf = std::vector<float>(16384, 0.0f);
    float* ext = nullptr;                       // set: the port uses the memory of another one
    float* audio_buffer(uint32_t) override { return ext ? ext : buf.data(); }
};

struct TestMidiBuffer : IMidiBuffer {
    struct Ev { uint32_t frame; std::vector<uint8_t> data; };
    std::vector<Ev> ev;
    DspMidiEvent last;
    void clear() override { ev.clear(); }
    uint32_t event_count() const override { return (uint32_t)ev.size(); }
    bool get_event(uint32_t i, DspMidiEvent& e) override {
        if (i >= ev.size()) return false;
        e.frame = ev[i].frame; e.data = ev[i].data.data(); e.size = (uint32_t)ev[i].data.size();
        return true;
    }
    bool write_event(uint32_t frame, const uint8_t* d, uint32_t n) override {
        ev.push_back({frame, std::vector<uint8_t>(d, d + n)});
        return true;
    }
};

struct TestMidiPort : IMidiPort {
    TestMidiBuffer mb;
    IMidiBuffer* midi_buffer(uint32_t) override { return &mb; }
};

struct TestEngine : IDspEngine {
    std::string name;
    ProcessCallback cb = nullptr;
    void* ud = nullptr;
    bool active = false, closed = false;
    bool alias = false;                         // the outputs share the memory of the inputs
    uint32_t latency = 0;
    std::map<std::string, TestAudioPort*> audio_in, audio_out;
    std::map<std::string, TestMidiPort*> midi_in, midi_out;

    bool open(const std::string& n) override { name = n; return true; }
    bool activate() override { active = true; return true; }
    void deactivate() override { active = false; }
    void close() override { closed = true; }
    std::string instance_name() const override { return name; }
    uint32_t sample_rate() const override { return 48000; }
    uint32_t buffer_size() const override { return 256; }
    void set_process_callback(ProcessCallback c, void* u) override { cb = c; ud = u; }
    void set_latency(uint32_t s) override { latency = s; }
    std::unique_ptr<IDspPort> create_audio_port(const std::string& n, bool in) override {
        auto p = std::make_unique<TestAudioPort>();
        if (alias && !in) p->ext = audio_in[n == "out_L" ? "in_L" : "in_R"]->buf.data();
        (in ? audio_in : audio_out)[n] = p.get();
        return p;
    }
    std::unique_ptr<IDspPort> create_midi_port(const std::string& n, bool in) override {
        auto p = std::make_unique<TestMidiPort>();
        (in ? midi_in : midi_out)[n] = p.get();
        return p;
    }
    void run(uint32_t n) { if (cb) cb(n, ud); }
};

