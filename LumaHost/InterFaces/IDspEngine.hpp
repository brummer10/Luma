
/*
 * IDspEngine.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "HostTransport.hpp"

#include <memory>
#include <functional>
#include <string>
#include <vector>
#include <cstdint>

// The block size the plugins are told as bufsz:maxBlockLength, whatever the engine
// runs with now. An engine may change its block size while the plugins run (PipeWire
// does), it has to stay below this. The engine's own size counts if it is larger.
inline constexpr uint32_t MAX_BLOCK_LENGTH = 8192;

/****************************************************************
    IDspEngine.hpp - define a engine backend for Luma LV2 host

****************************************************************/


struct DspMidiEvent {
    uint32_t frame;
    const uint8_t* data;
    uint32_t size;
};

class IMidiBuffer {
public:
    virtual ~IMidiBuffer() = default;

    virtual void clear() = 0;
    virtual uint32_t event_count() const = 0;
    virtual bool get_event(uint32_t index, DspMidiEvent& ev) = 0;
    virtual bool write_event(
        uint32_t frame,
        const uint8_t* data,
        uint32_t size) = 0;
};

class IDspPort {
public:
    virtual ~IDspPort() = default;
};

class IAudioPort : public IDspPort {
public:
    virtual float* audio_buffer(uint32_t nframes) = 0;
};

class IMidiPort : public IDspPort {
public:
    virtual IMidiBuffer* midi_buffer(uint32_t nframes) = 0;
};

class IDspEngine {
public:
    using ProcessCallback = void (*)(uint32_t nframes, void* userdata);

    virtual ~IDspEngine() = default;

    virtual bool open(const std::string& name) = 0;
    virtual bool activate() = 0;
    virtual void deactivate() = 0;
    virtual void close() = 0;

    // name of this engine instance (e.g. the JACK client name), may be empty
    virtual std::string instance_name() const { return {}; }

    virtual uint32_t sample_rate() const = 0;
    virtual uint32_t buffer_size() const = 0;

    virtual void set_process_callback(ProcessCallback cb, void* userdata) = 0;

    // transport of the current block, call it from the process callback only
    virtual HostTransport transport() { return {}; }

    // latency of the plugin in samples, may be called from the realtime thread.
    // The internal graph delays the signals of parallel paths to match it.
    virtual void set_latency(uint32_t /*samples*/) {}

    virtual std::unique_ptr<IDspPort>
        create_audio_port(const std::string& name, bool input) = 0;

    virtual std::unique_ptr<IDspPort>
        create_midi_port(const std::string& name, bool input) = 0;
};
