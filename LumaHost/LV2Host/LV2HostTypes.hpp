
/*
 * LV2HostTypes.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */


#pragma once

#include <string>

/****************************************************************
    Generic URI + Label pair
    Used by:
        - IHostUiBridge
        - LV2PluginRegistry
        - host front-end
****************************************************************/

#define LV2_UI__INTERNAL "http://lv2plug.in/ns/extensions/ui#internalUi"

struct InfoPair {
    std::string uri;
    std::string label;
};

// what the plugin browser shows about a plugin
struct PluginInfo {
    bool valid = false;
    std::string klass;      // plugin class (Compressor, Reverb ...)
    std::string author;
    std::string ui;         // UI types, e.g. "X11, GTK2" ("none" without a UI)
    int audio_in = 0, audio_out = 0;
    bool midi_in = false, midi_out = false;
};

struct EnumPair {
    float val;
    std::string label;
};
