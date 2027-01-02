
/*
 * PluginDriver.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "IDspEngine.hpp"
#include "InternalGraph.hpp"      // FixedMidiBuffer
#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

/****************************************************************
    PluginDriver.hpp - the driver of the internal graph when Luma
        is a plugin: the host calls run() for each block, run()
        hands the block to the graph (the process callback).

        The graph sees the same as with the JACK driver: audio ports
        "in_N" and "out_N", a midi in and a midi out port.

        run() is realtime safe. Everything else is for the thread
        that sets the plugin up.
****************************************************************/

class PluginDriver : public IDspEngine {
public:
    // block: the largest block the graph is run with, bigger blocks of the host are cut
    PluginDriver(uint32_t sample_rate, uint32_t block = 4096)
        : sr_(sample_rate), bs_(block), scratch_(block, 0.0f) {}

    bool open(const std::string& name) override { name_ = name; return true; }
    bool activate() override { active_ = true; return true; }
    void deactivate() override { active_ = false; }
    void close() override {}

    std::string instance_name() const override { return name_; }
    uint32_t sample_rate() const override { return sr_; }
    uint32_t buffer_size() const override { return bs_; }

    void set_process_callback(ProcessCallback cb, void* userdata) override {
        cb_ = cb;
        ud_ = userdata;
    }

    std::unique_ptr<IDspPort> create_audio_port(const std::string&, bool input) override {
        auto p = std::make_unique<AudioPort>();
        if (input) {
            in_copy_.emplace_back(bs_, 0.0f);
            p->buf = in_copy_.back().data();
            in_ports_.push_back(p.get());
        } else {
            p->buf = scratch_.data();
            out_ports_.push_back(p.get());
        }
        return p;
    }

    std::unique_ptr<IDspPort> create_midi_port(const std::string&, bool input) override {
        auto p = std::make_unique<MidiPort>();
        (input ? midi_in_port_ : midi_out_port_) = p.get();
        return p;
    }

    // The transport of the next block, set before run()
    void set_transport(const HostTransport& t) { host_transport_ = t; }
    HostTransport transport() override { return chunk_transport_; }

    // The midi events of the next block (frame = offset in the block). The host
    // thread fills it before run(), run() empties it.
    FixedMidiBuffer& midi_in() { return midi_in_; }
    // what the graph sent to the midi out port during the last run()
    FixedMidiBuffer& midi_out() { return midi_out_; }

    // One block of the host. in/out: channel pointers of the host, may be the
    // same buffers (in place). Realtime safe.
    void run(uint32_t n, float* const* in, uint32_t nin, float* const* out, uint32_t nout) {
        midi_out_.clear();
        if (!active_ || !cb_) {                       // nothing to run: pass the signal
            for (uint32_t c = 0; c < nout; ++c) {
                if (c < nin && in[c] != out[c]) std::memcpy(out[c], in[c], n * sizeof(float));
                else if (c >= nin) std::memset(out[c], 0, n * sizeof(float));
            }
            midi_in_.clear();
            return;
        }
        uint32_t done = 0;
        while (done < n) {
            const uint32_t c = (std::min)(n - done, bs_);
            // The inputs are copied: the host may give the same buffers for in and out.
            for (size_t i = 0; i < in_ports_.size(); ++i) {
                if (i < nin) std::memcpy(in_ports_[i]->buf, in[i] + done, c * sizeof(float));
                else         std::memset(in_ports_[i]->buf, 0, c * sizeof(float));
            }
            for (size_t i = 0; i < out_ports_.size(); ++i)
                out_ports_[i]->buf = i < nout ? out[i] + done : scratch_.data();

            if (midi_in_port_) {
                FixedMidiBuffer& b = midi_in_port_->buf;
                b.clear();
                DspMidiEvent ev;
                for (uint32_t k = 0; midi_in_.get_event(k, ev); ++k)
                    if (ev.frame >= done && ev.frame < done + c)
                        b.write_event(ev.frame - done, ev.data, ev.size);
            }
            if (midi_out_port_) midi_out_port_->buf.clear();

            // a cut block: this part starts "done" samples later
            chunk_transport_ = host_transport_;
            if (chunk_transport_.playing && chunk_transport_.has_position) {
                chunk_transport_.frame += done;
                chunk_transport_.position += done * chunk_transport_.tempo / (60.0 * sr_);
            }

            cb_(c, ud_);

            if (midi_out_port_) {
                FixedMidiBuffer& b = midi_out_port_->buf;
                DspMidiEvent ev;
                for (uint32_t k = 0; b.get_event(k, ev); ++k)
                    midi_out_.write_event(ev.frame + done, ev.data, ev.size);
            }
            done += c;
        }
        midi_in_.clear();
    }

private:
    struct AudioPort : IAudioPort {
        float* buf = nullptr;
        float* audio_buffer(uint32_t) override { return buf; }
    };
    struct MidiPort : IMidiPort {
        FixedMidiBuffer buf;
        IMidiBuffer* midi_buffer(uint32_t) override { return &buf; }
    };

    std::string name_;
    uint32_t sr_, bs_;
    bool active_ = false;
    ProcessCallback cb_ = nullptr;
    HostTransport host_transport_, chunk_transport_;
    void* ud_ = nullptr;

    std::vector<float> scratch_;                    // where unused outputs go
    std::vector<std::vector<float>> in_copy_;       // the inputs of the host, copied
    std::vector<AudioPort*> in_ports_, out_ports_;  // owned by the graph
    MidiPort* midi_in_port_ = nullptr;
    MidiPort* midi_out_port_ = nullptr;
    FixedMidiBuffer midi_in_, midi_out_;
};
