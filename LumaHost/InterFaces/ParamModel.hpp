
/*
 * ParamModel.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "HostActions.hpp"
#include "IHostWindow.hpp"
#include "MidiLearn.hpp"

/****************************************************************
    ParamModel.hpp - what a host gives to the owner of the window
        factory to build an editor for a plugin without (usable)
        GUI. The editor is an IHostWindow, so show, hide and the
        geometry work as for the window of a plugin GUI.

        set() may be called from the thread of the toolkit, get()
        and text() call into the plugin: only from pump().
****************************************************************/

struct ParamModel {
    std::vector<HostActions::CtrlInfo> params;
    std::function<float(uint32_t)> get;
    std::function<void(uint32_t, float)> set;
    std::function<std::string(uint32_t, float)> text;   // the value as the plugin shows it
    MidiLearn* midi = nullptr;                          // null: no MIDI assignment
};

using ParamWindowFactory = std::function<std::unique_ptr<IHostWindow>(ParamModel)>;
