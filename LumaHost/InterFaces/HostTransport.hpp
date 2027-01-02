/*
 * HostTransport.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <cmath>
#include <cstdint>

/****************************************************************
    HostTransport.hpp - the transport at the start of a block, as
        the engine knows it and the hosts hand it to their plugins.
        The defaults are used when nobody provides a transport.
****************************************************************/

struct HostTransport {
    bool playing = false;
    bool has_position = false;  // position and frame are valid
    double tempo = 120.0;       // quarter notes per minute
    double position = 0.0;      // song position in quarter notes
    int64_t frame = 0;          // song position in samples
    int numerator = 4;
    int denominator = 4;

    double bar_length() const { return numerator * 4.0 / denominator; }
    double bar_number() const { return std::floor(position / bar_length()); }
    double bar_start() const { return bar_number() * bar_length(); }
};
